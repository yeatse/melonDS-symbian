// SPDX-License-Identifier: GPL-3.0-or-later
// Portable ARMv4T/ARMv5TE to ARMv6 block translator. It only needs an
// environment that can fetch code and price instructions, so the same code
// runs inside the emulator and in the fuzz test on the build machine.
//
// Register contract between blocks:
//   host r4-r11  guest r0-r7
//   host r3      guest r13
//   host r12     cycles left in the slice, signed
//   host r2      host address of guest address 0, above the page tables. See
//                window.h
//   host sp      Frame, which holds the other guest registers
//   host NZCVQ   guest NZCVQ
//   r0, r1, lr   scratch
#pragma once
#include "list_sender.h"
#include <cstdint>
#include <cstring>

namespace belle::rec {
using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using s32 = int32_t;

// Stack frame of the generated code. Word offsets are part of the ABI
// between the shared stubs, the blocks and the C++ helpers.
struct Frame {
    u32 r[16]; // r15 holds the exit address, bit 0 selects Thumb
    u32 cpsr;  // control bits of the guest CPSR
    u32 flags; // guest flags across a slow access
    u32 link;  // return address of a slow access
    s32 cycles;
    u32 table, hash;
    struct Context *context;
    u32 aux;
};
static_assert(sizeof(void *) != 4 || sizeof(Frame) == 24 * 4);
constexpr u32 FrameBytes = 24 * 4;
enum : u32 { Cpsr = 64, Flags = 68, Link = 72, Cycles = 76, Table = 80, Hash = 84, Ctx = 88, Aux = 92 };

// Shared with the entry and exit stubs. Everything is one word wide.
struct Context {
    u32 *regs, *cpsr;
    u32 table, hash;
    u32 load, store, multi, abort; // helper entry points, stub address
    s32 cycles;
    u32 pc, aux;
    u32 special;    // helper for system instructions
    const u8 *irq;  // set while an interrupt is requested
    u32 *ime, *ie, *iflag;
    u32 *gx;        // end of the words waiting for the geometry engine
    u32 miss;       // helper for an access whose page is not in the tables
    u8 *math;       // registers of the math unit, then "pending" of both parts
    u32 finish;     // helper that calculates what is pending
    u32 *bank[16];  // r13, r14 and SPSR by the low bits of the mode, null for user, system and FIQ
    u32 *half;      // set between both words of a vertex, see GPU3D::PortHalf
};
enum : u32 {
    CRegs = 0, CCpsr = 4, CTable = 8, CHash = 12, CLoad = 16, CStore = 20, CMulti = 24,
    CAbort = 28, CCycles = 32, CPC = 36, CAux = 40, CSpecial = 44, CIrq = 48,
    CIme = 52, CIe = 56, CIf = 60, CGx = 64, CMiss = 68, CMath = 72, CFinish = 76, CBank = 80, CHalf = 144,
};

// Exit reasons in Context::aux. Anything else is the address of a branch
// that wants to be linked to the block at Context::pc.
enum Reason : u32 { Slice, Interpret, Lookup, Aborted, Idle, CheckIRQ, Stale, ReasonCount };

constexpr u32 HashBits = 14;
// Neighbours in the code are neighbours in the cache. Two Thumb instructions
// in one word use both halves of a pair.
constexpr u32 HashPlace(u32 key) { return key >> 2 & ((1u << HashBits) - 1); }

// Description of a slow access. Two words follow the call.
//   word 0: guest pc
//   word 1: see Pack, bits 20-23 name the stored register of a swap
struct Access {
    enum Kind : u32 { Word, Byte, Half, SByte, SHalf, Double, Swap, SwapByte, Drain };
    static constexpr u32 Pack(u32 cost, u32 rd, u32 kind) { return cost | rd << 12 | kind << 16; }
    // Bit 16 of the list selects a load.
    // Drain is not an access: the buffer behind Context::gx is full.
    static constexpr u32 Multi(u32 cost, u32 list) { return cost << 17 | list; }
};

// A device register the block accesses without help
struct Port {
    enum Kind : u8 {
        None,
        Slow,      // side effects, but certainly not memory
        Load,      // plain word at "host"
        Store,     // same, "flag" becomes 1
        Interrupt, // IME, IE or IF
        Push,      // command word for the geometry engine
    } kind = None;
    bool half = false; // width of the host variable
    u32 host = 0, flag = 0;
};
constexpr u32 PushBytes = 1024; // size and alignment of the buffer

// A call of the BIOS that reads a table: r0 = table[r0] and r1 = its address.
struct BiosTable {
    u32 size = 0, host = 0, base = 0, cost = 0; // number of entries, 0 if it is something else
    bool half = false;
};

// A system instruction is handled by C++ without leaving the block. The call
// is followed by the guest pc with the Thumb bit, the ARM encoding and the
// cycles up to and including the instruction. The helper returns one of
// these, or a reason for leaving plus Exit. It charges the cycles unless the
// block continues, and stores the address to go to in Frame::r[15].
enum Outcome : u32 { Continue, Dispatch, Exit };
// What the helper has to do, in the upper half of the third word.
enum class Action : u32 {
    Call,       // SWI
    LoadUser, StoreUser, // LDM^, STM^
    Coprocessor,
    ReadSaved,  // MRS SPSR
    WriteSaved, // MSR SPSR
    WriteMode,  // MSR CPSR
    Return,     // MOVS PC, SUBS PC
    Hook,       // a known routine starts here, the second word is a Routine
};
// Routines of the DS system library that are recognized by their code. The
// helper does the work and the block goes on behind it, or it does nothing
// and the block runs the original.
enum class Routine : u32 {
    None,
    Wake,  // interrupt handler, about to wake the threads that wait for one
    Send,  // words from r0 to the fixed address r1 until r0 reaches r12
    Copy,  // words from r0 to r1 until r1 reaches r12
    Clear, // r0 to the words from r1 to r12
    Copy16,  // half-words from r0 to r1, r12 is the offset and r2 its end
    Clear16, // r0 to the half-words from r1, r3 is the offset and r2 its end
    Card,  // words of the game card to memory, see CardLoop
    List,  // display list for the geometry engine, see ListSender
    Mic,   // interrupt of the timer that samples the microphone, see MicSampler
};
// Takes one sample of the microphone and puts it into a ring buffer. Games that
// listen all the time do this more than a hundred times per frame.
struct MicSampler {
    u32 state; // address of the literal that tells where its variables are
    template <class Fetch> bool Parse(u32 pc, Fetch &&fetch) {
        static constexpr u32 code[] = {0xe92d40f0, 0, 0xe1d452b6, 0xe2050004, 0xe3500004, 0xe1d463b8};
        u32 op;
        for (u32 i = 0; i < 6; ++i) {
            if (!fetch(pc + 4 * i, op) || (code[i] && op != code[i]) || (!code[i] && op >> 12 != 0xe59f4))
                return false;
            if (!code[i])
                state = pc + 4 * i + 8 + (op & 0xfff);
        }
        return true;
    }
};
// The loop that polls the game card and stores what it delivers. Every version
// of the library has its own registers for it.
struct CardLoop {
    u32 control, data, base; // registers with addresses
    u32 index, bytes;        // words so far, and 4 times that or 16
    u32 limit;               // words
    template <class Fetch> bool Parse(u32 pc, Fetch &&fetch) {
        u32 op[11];
        if (!fetch(pc, op[0]) || (op[0] & 0xfff00fff) != 0xe5900000) // ldr status,[control]
            return false;
        for (u32 i = 1; i < 11; ++i)
            if (!fetch(pc + 4 * i, op[i]))
                return false;
        const u32 status = op[0] >> 12 & 15;
        control = op[0] >> 16 & 15;
        const u32 scratch = op[3] >> 12 & 15;
        // Either tst or ands with a register that is written again before its next use
        const auto test = [&](u32 op, u32 mask) {
            const u32 to = op >> 12 & 15;
            return op == (0xe3100000 | mask | status << 16) ||
                   (op == (0xe2100000 | mask | status << 16 | to << 12) && to == scratch);
        };
        if (!test(op[1], 0x502) || (op[2] & 0xffffff00) != 0x0a000000)
            return false; // tst status,#0x800000; beq
        const u32 end = 4 + (op[2] & 255);
        if (end < 7 || end > 8 || !test(op[end], 0x102) ||
            op[end + 1] != (0x1a000000 | (0xffffffu & (0u - end - 3))))
            return false; // tst status,#0x80000000; bne
        if ((op[3] & 0xfff00fff) != 0xe5900000)
            return false; // ldr temp,[data]
        const u32 temp = op[3] >> 12 & 15;
        data = op[3] >> 16 & 15;
        bytes = 16;
        limit = 128;
        const auto next = [](u32 op, u32 by) { // addlo r,r,#by
            return (op & 0xfff00fff) == (0x32800000 | by) && (op >> 16 & 15) == (op >> 12 & 15);
        };
        if (end == 7 && ((op[4] & 0xfff0ffff) == 0xe3500080 || (op[4] & 0xfff0ffff) == 0xe3500c02)) {
            limit = op[4] & 0x80 ? 128 : 512;
            index = op[4] >> 16 & 15; // cmp index,#limit; strlo temp,[base,index,lsl #2]
            base = op[5] >> 16 & 15;
            return op[5] == (0x37800100 | base << 16 | temp << 12 | index) && next(op[6], 1) &&
                   (op[6] >> 16 & 15) == index;
        }
        if (end != 8)
            return false;
        if ((op[4] & 0xfff0ffff) == 0xe3500c02) {
            bytes = op[4] >> 16 & 15; // cmp bytes,#0x200; strlo temp,[base,index,lsl #2]
            base = op[5] >> 16 & 15;
            index = op[5] & 15;
            return op[5] == (0x37800100 | base << 16 | temp << 12 | index) && next(op[6], 4) &&
                   (op[6] >> 16 & 15) == bytes && next(op[7], 1) && (op[7] >> 16 & 15) == index;
        }
        if ((op[4] & 0xffff0ff0) == 0xe1a00100) {
            const u32 at = op[4] >> 12 & 15; // mov at,index,lsl #2; cmp at,#0x200; strlo temp,[base,at]
            index = op[4] & 15;
            base = op[6] >> 16 & 15;
            return op[5] == (0xe3500c02 | at << 16) && op[6] == (0x37800000 | base << 16 | temp << 12 | at) &&
                   next(op[7], 1) && (op[7] >> 16 & 15) == index;
        }
        return false;
    }
};
constexpr u32 WakeSkip = 0x50; // from the hook to the code behind the queue
// The code that wakes the queue, in the orders of old and new libraries. Tells
// where the address of the queue is.
template <class Fetch> bool FindQueue(u32 pc, Fetch &&fetch, u32 &literal) {
    u32 op[6];
    for (u32 i = 0; i < 6; ++i)
        if (!fetch(pc + 4 * i, op[i]) || (!i && op[0] >> 12 != 0xe59fc && op[0] != 0xe3a02001))
            return false;
    const u32 at = op[0] == 0xe3a02001 ? 2 : 0; // ldr ip,[pc,#x]
    literal = pc + 4 * at + 8 + (op[at] & 0xfff);
    return op[at] >> 12 == 0xe59fc && op[1] == 0xe3a03000 && op[at ? 3 : 2] == 0xe59cc000 &&
           (at || op[3] == 0xe3a02001) && op[4] == 0xe35c0000 && op[5] == 0x0a00000d;
}
template <class Fetch> Routine Recognize(u32 pc, Fetch &&fetch) {
    static constexpr struct {
        Routine kind;
        u32 count, code[5];
    } known[] = {
        {Routine::Send, 5, {0xe150000c, 0xb8b00004, 0xb5812000, 0xbafffffb, 0xe12fff1e}},
        {Routine::Copy, 5, {0xe151000c, 0xb8b00004, 0xb8a10004, 0xbafffffb, 0xe12fff1e}},
        {Routine::Clear, 4, {0xe151000c, 0xb8a10001, 0xbafffffc, 0xe12fff1e}},
        {Routine::Copy16, 5, {0xe15c0002, 0xb19030bc, 0xb18130bc, 0xb28cc002, 0xbafffffa}},
        {Routine::Clear16, 4, {0xe1530002, 0xb18100b3, 0xb2833002, 0xbafffffb}},
    };
    u32 op;
    if (!fetch(pc, op))
        return Routine::None;
    if (u32 literal; FindQueue(pc, fetch, literal))
        return Routine::Wake;
    if (CardLoop loop; loop.Parse(pc, fetch))
        return Routine::Card;
    if (MicSampler sampler; sampler.Parse(pc, fetch))
        return Routine::Mic;
    if (ListSender sender; sender.Parse(pc, fetch))
        return Routine::List;
    for (const auto &k : known) {
        if (op != k.code[0])
            continue;
        u32 n = 1, next;
        while (n < k.count && fetch(pc + 4 * n, next) && next == k.code[n])
            ++n;
        if (n == k.count)
            return k.kind;
    }
    return Routine::None;
}
inline Action ActionOf(u32 op) {
    if ((op & 0x0f000000) == 0x0f000000)
        return Action::Call;
    if ((op & 0x0e000000) == 0x08000000)
        return op & (1 << 20) ? Action::LoadUser : Action::StoreUser;
    if ((op & 0x0f000010) == 0x0e000010)
        return Action::Coprocessor;
    if ((op & 0x0fbf0fff) == 0x010f0000)
        return Action::ReadSaved;
    if ((op & 0x0db0f000) == 0x0120f000)
        return op & (1 << 22) ? Action::WriteSaved : Action::WriteMode;
    return Action::Return;
}

struct Stubs {
    u32 enter, exit, dispatch, load, store, loadMulti, storeMulti, abort, special, interrupt, end;
    // Ends of blocks, see Translator::Leave
    u32 out, link, slice;
    u32 late;  // makes the code for a Site
    u32 stale; // replaces the first word of a block whose guest code has changed
    // Page lookups for stores, by [alignment][register of the address][flags
    // live]. They leave the distance to host memory in r1.
    u32 guard[4][10][2];
    // The same for [words][flags live]. r0 becomes the host address.
    u32 multi[17][2];
    // One for any number of words, by [flags live]. It is used first
    // since every other stub needs room in the cache. It gives up when the
    // address is close to the end of a page and the next one lies elsewhere
    // in host memory, and the exact one takes its place.
    u32 any[2];
    // Like load and store for places that have met the math unit. The value
    // of a store is in r1.
    u32 math[2], mathStore[2]; // [half-word]
    u32 send;                  // like special for Routine::Send
    // Like special with an operand in r0: MSR CPSR_c or CPSR_fc with a new mode
    // and its value, a return from an exception and its target.
    u32 mode, back;
    // Like mathStore for the ports of the geometry engine
    u32 command;
    // The end of a block behind a store that has started a DMA transfer
    u32 suspend;
    static constexpr u32 Slot(unsigned reg) { return reg ? reg - 2 : 0; } // r0, r3-r11
};

// One access to memory in a block. A store starts with a call of a guard, and
// the transfer itself follows. A load goes straight to the window of the CPU.
// When the page turns out to be unknown for good, or the load faults, the first
// word becomes a branch to code that EmitSlow makes for this place.
struct Site {
    u32 at;   // word offset of the first word in the arena
    u32 pc;   // bit 0 selects Thumb
    u32 info; // see Access::Pack
    u32 list; // registers of a multiple transfer
    u8 addr, words; // host register, length of the transfer
    bool load, multi, flags;
    // A load without a guard. "unsure": nothing is known about the alignment,
    // so it takes a form that needs none (bytes, half-words) or that faults.
    // "assumed": an earlier access of the block has shown it.
    bool fast, unsure, assumed;
    bool far; // a fast load from the stack while the DTCM hides main RAM
    // Instead of an access the way out behind a conditional branch. Many are
    // never taken, so they get their code when that happens. "pc" is the
    // target, "info" the cycles, "list" the live flags.
    bool exit;
    u32 branch; // word offset of the branch that leads here
};

constexpr u32 AL = 14u << 28;
constexpr int HostOf(unsigned g) { return g < 8 ? int(g + 4) : g == 13 ? 3 : -1; }

class Assembler {
public:
    u32 *out;      // words in this address space
    u32 used = 0;  // current word
    u32 limit;
    bool failed = false;
    explicit Assembler(u32 *p, u32 words) : out(p), limit(words) {}
    u32 Put(u32 w) {
        if (used >= limit) {
            failed = true;
            return used;
        }
        out[used] = w;
        return used++;
    }
    static u32 Offset(u32 from, u32 to) { return (to - from - 2) & 0xffffff; }
    u32 B(u32 to, u32 cond = 14) { return Put(cond << 28 | 0x0a000000 | Offset(used, to)); }
    // Take cycles off the rest of the slice in r12.
    void Charge(u32 n, bool flags) {
        while (n > 255) {
            Put(0xe24ccc01); // sub r12,r12,#256
            n -= 256;
        }
        Put((flags ? 0xe25cc000 : 0xe24cc000) | n);
    }
    u32 BL(u32 to) { return Put(AL | 0x0b000000 | Offset(used, to)); }
    void Fix(u32 site) { Fix(site, used); }
    void Fix(u32 site, u32 to) {
        if (!failed)
            out[site] = (out[site] & 0xff000000) | Offset(site, to);
    }
    static bool Immediate(u32 v, u32 &enc) {
        for (u32 rot = 0; rot < 16; ++rot) {
            const u32 x = rot ? (v << (rot * 2)) | (v >> (32 - rot * 2)) : v;
            if (x < 256) {
                enc = rot << 8 | x;
                return true;
            }
        }
        return false;
    }
    // Frame slot transfers
    void Load(unsigned host, u32 offset, u32 cond = 14) {
        Put(cond << 28 | 0x059d0000 | host << 12 | offset);
    }
    void Store(unsigned host, u32 offset, u32 cond = 14) {
        Put(cond << 28 | 0x058d0000 | host << 12 | offset);
    }
    void Move(unsigned rd, unsigned rm, u32 cond = 14) {
        if (rd != rm)
            Put(cond << 28 | 0x01a00000 | rd << 12 | rm);
    }
    void SaveFlags(unsigned rd) { Put(0xe10f0000 | rd << 12); }
    void RestoreFlags(unsigned rm) { Put(0xe128f000 | rm); }
};

// Look up the page of "words" words at the address in "addr", which leaves the
// distance to host memory in r1. The result is the branch taken without any.
// Changes the flags.
inline u32 EmitGuard(Assembler &a, unsigned addr, bool store, u32 align, u32 words = 1, u32 *cross = nullptr) {
    if (cross)
        *cross = ~0u;
    if (words > 1) {
        a.Put(0xe1a01a00 | addr);   // mov r1,addr,lsl #20
        u32 enc;
        Assembler::Immediate((4 * words - 4) << 20, enc);
        a.Put(0xe3710000 | enc);    // cmn r1,#..
    }
    a.Put(0xe1e01620 | addr);       // mvn r1,addr,lsr #12
    if (!store)
        a.Put(0xe2411601);          // sub r1,r1,#1<<20, see window::ReadEntry
    a.Put(0xe7921101);              // ldr r1,[r2,r1,lsl #2]
    // Carry set means that the last word lies in the next page.
    if (words > 1)
        *cross = a.B(0, 2);
    a.Put(0xe3510001);              // cmp r1,#1
    if (!align)
        return a.B(0, 3);
    a.Put(0x23100000 | addr << 16 | align); // tstcs addr,#align
    return a.B(0, 1);
}
// The transfer behind a guard, or one that needs none
inline void EmitAccess(Assembler &a, const Site &s) {
    const auto commit = [&](unsigned g, unsigned host) {
        if (HostOf(g) < 0)
            a.Store(host, g * 4);
    };
    if (!s.multi) {
        const unsigned rd = s.info >> 12 & 15, kind = s.info >> 16 & 15;
        const u32 bias = s.fast ? 2 : 1;
        u32 addr = s.addr;
        if (s.fast && s.far) {
            a.Put(0xe2801409 | addr << 16); // add r1,addr,#FarBytes
            addr = 1;
        }
        u32 at = bias | addr << 16;
        const bool check = s.fast && s.unsure && (kind == Access::Word || kind == Access::Double);
        if (check || kind == Access::Double) {
            a.Put(0xe0801000 | bias << 16 | addr); // add r1,bias,addr
        } else if (s.fast && s.unsure && kind != Access::Byte && kind != Access::SByte) {
            a.Put(0xe3c01001 | addr << 16); // bic r1,addr,#1: both CPUs ignore it
            at = bias | 1 << 16;
        }
        for (unsigned k = 0; k < (kind == Access::Double ? 2 : 1); ++k) {
            const int host = HostOf(rd + k);
            // r0 for loads: a loaded program counter is expected there
            const unsigned h = host >= 0 ? host : s.load && !k && kind != Access::Double ? 0 : 14;
            if (!s.load && host < 0)
                a.Load(h, (rd + k) * 4);
            if (check && !k) {
                a.Put(0xe8910000 | 1u << h); // ldmia r1,{h}: faults unless aligned
            } else if (kind == Access::Double) {
                a.Put((s.load ? 0xe5910000 : 0xe5810000) | h << 12 | k * 4);
            } else {
                static constexpr u32 loads[] = {0xe7900000, 0xe7d00000, 0xe19000b0, 0xe19000d0, 0xe19000f0};
                static constexpr u32 stores[] = {0xe7800000, 0xe7c00000, 0xe18000b0};
                a.Put((s.load ? loads : stores)[kind] | at | h << 12);
            }
            if (s.load && rd != 15)
                commit(rd + k, h);
        }
        return;
    }
    if (s.fast)
        a.Put(0xe0820000);          // add r0,r2,r0
    if (s.fast && s.far)
        a.Put(0xe2800409);          // add r0,r0,#FarBytes
    // Pinned registers keep their order, so one host transfer works.
    const u32 regs = s.list & 0xffff, fast = regs & 255;
    if (fast)
        a.Put((s.load ? 0xe8900000 : 0xe8800000) | (regs >> 8 ? 1u << 21 : 0) | fast << 4);
    u32 rest = regs >> 8 << 8;
    while (rest) {
        const unsigned g = __builtin_ctz(rest);
        rest &= rest - 1;
        if (g == 15) {
            a.Put(0xe5900000);      // ldr r0,[r0]
            break;
        }
        if (g == 13) {
            a.Put(s.load ? 0xe4903004 : 0xe4803004);
            continue;
        }
        const unsigned next = rest ? __builtin_ctz(rest) : 15;
        if (next < 15 && next != 13) {
            rest &= rest - 1;
            if (s.load) {
                a.Put(0xe8b04002);  // ldmia r0!,{r1,lr}
                a.Store(1, g * 4);
                a.Store(14, next * 4);
            } else {
                a.Load(1, g * 4);
                a.Load(14, next * 4);
                a.Put(0xe8a04002);
            }
        } else if (s.load) {
            a.Put(0xe4901004);
            a.Store(1, g * 4);
        } else {
            a.Load(1, g * 4);
            a.Put(0xe4801004);
        }
    }
}
// Code for a place that meets more than plain memory. "a" writes to the arena
// itself, the caller turns the call at the site into a branch to it.
constexpr u32 SlowWords = 64;
struct Stubs;
inline void EmitSlow(Assembler &a, const Stubs &stubs, const Site &s, u32 met = 0);

// Entry, exit, dispatch and slow access stubs, shared by all blocks.
inline Stubs EmitStubs(Assembler &a) {
    Stubs s{};
    // u32 Enter(Context *, const u32 *code, s32 cycles)
    s.enter = a.used;
    a.Put(0xe92d4ff1);              // push {r0,r4-r11,lr}
    a.Put(0xe24dd000 | FrameBytes); // sub sp,sp,#frame
    a.Put(0xe1a0c002);              // mov r12,r2
    a.Put(0xe1a0e001);              // mov lr,r1
    a.Store(0, Ctx);
    a.Put(0xe5902000 | CRegs);      // ldr r2,[r0]
    a.Put(0xe2823020);              // add r3,r2,#32
    a.Put(0xe89307f0);              // ldmia r3,{r4-r10}
    a.Put(0xe28d3020);              // add r3,sp,#32
    a.Put(0xe88307f0);              // stmia r3,{r4-r10}
    a.Put(0xe1a03009);              // mov r3,r9 (guest r13)
    a.Put(0xe8920ff0);              // ldmia r2,{r4-r11}
    a.Put(0xe5901000 | CHash);
    a.Store(1, Hash);
    a.Put(0xe5902000 | CTable);
    a.Store(2, Table);
    a.Put(0xe5901000 | CCpsr);
    a.Put(0xe5911000);              // ldr r1,[r1]
    a.Store(1, Cpsr);
    a.RestoreFlags(1);
    a.Put(0xe1a0f00e);              // mov pc,lr

    // r0 = guest address, r1 = reason or branch site, flags live
    s.exit = a.used;
    a.SaveFlags(14);
    a.Store(3, 52);
    a.Load(2, Ctx);
    a.Put(0xe5820000 | CPC);
    a.Put(0xe5821000 | CAux);
    a.Put(0xe582c000 | CCycles);
    a.Put(0xe5920000 | CRegs);
    a.Put(0xe8a00ff0);              // stmia r0!,{r4-r11}
    a.Put(0xe28dc020);              // add r12,sp,#32
    a.Put(0xe89c07f0);              // ldmia r12,{r4-r10}
    a.Put(0xe88007f0);              // stmia r0,{r4-r10}
    a.Load(0, Cpsr);
    a.Put(0xe20ee4f8);              // and lr,lr,#0xf8000000
    a.Put(0xe3c004f8);              // bic r0,r0,#0xf8000000
    a.Put(0xe180000e);              // orr r0,r0,lr
    a.Put(0xe592e000 | CCpsr);
    a.Put(0xe58e0000);              // str r0,[lr]
    const u32 leave = a.used;
    a.Put(0xe1a00001);              // mov r0,r1
    a.Put(0xe28dd000 | (FrameBytes + 4));
    a.Put(0xe8bd8ff0);              // pop {r4-r11,pc}

    // C++ already published the state of the exception.
    s.abort = a.used;
    a.Load(2, Ctx);
    a.Load(12, Cycles);
    a.Put(0xe582c000 | CCycles);
    a.Put(0xe3a01000 | Aborted);
    a.Put(0xe5821000 | CAux);
    a.B(leave);

    // A store returns here if the CPU has to wait before the next instruction,
    // whose address is in the frame.
    s.suspend = a.used;
    a.Put(0xe89d0ff0);              // ldmia sp,{r4-r11}
    a.Load(0, 60);
    a.Load(1, Flags);
    a.RestoreFlags(1);
    a.Put(0xe3a01000 | Slice);
    a.B(s.exit);

    // r0 = guest address with the Thumb bit, cycles already charged
    s.dispatch = a.used;
    a.SaveFlags(14);
    a.Put(0xe35c0000);              // cmp r12,#0
    const u32 stop = a.B(0, 13);    // ble
    a.Load(1, Hash);
    a.Put(0xe1a02120);              // mov r2,r0,lsr #2, see HashPlace
    a.Put(0xe1a02002 | (32 - HashBits) << 7);
    a.Put(0xe0811022 | (29 - HashBits) << 7); // add r1,r1,r2,lsr #..
    a.Put(0xe5912000);              // ldr r2,[r1]
    a.Put(0xe1520000);              // cmp r2,r0
    const u32 second = a.B(0, 1);
    const u32 found = a.used;
    a.Put(0xe5911004);              // ldr r1,[r1,#4]
    a.Load(2, Table);
    a.RestoreFlags(14);
    a.Put(0xe1a0f001);              // mov pc,r1
    // The other half of the pair, which lies in the same line of the cache
    a.Fix(second);
    a.Put(0xe2211008);              // eor r1,r1,#8
    a.Put(0xe5912000);
    a.Put(0xe1520000);
    a.B(found, 0);
    a.Put(0xe3a01000 | Lookup);
    const u32 join = a.B(0);
    a.Fix(stop);
    a.Put(0xe3a01000 | Slice);
    a.Fix(join);
    a.RestoreFlags(14);
    a.B(s.exit);

    // Flags already stored in the frame
    s.special = a.used;
    a.Put(0xe88d0ff0);              // stmia sp,{r4-r11}
    a.Store(3, 52);
    a.Store(12, Cycles);
    a.Store(14, Link);
    a.Put(0xe1a0100e);              // mov r1,lr
    a.Load(12, Ctx);
    a.Put(0xe1a0000d);              // mov r0,sp
    a.Put(0xe59c3000 | CSpecial);
    a.Put(0xe12fff33);              // blx r3
    a.Put(0xe3500001);              // cmp r0,#1
    a.Load(1, Flags);
    a.Load(12, Cycles);
    a.Load(3, 52);
    a.Load(2, Table);
    a.Put(0xe89d0ff0);              // ldmia sp,{r4-r11}
    {
        const u32 other = a.B(0, 2);
        a.Load(14, Link);
        a.RestoreFlags(1);
        a.Put(0xe28ef00c);          // add pc,lr,#12
        a.Fix(other);
        const u32 leave = a.B(0, 8);
        a.Load(0, 60);
        a.RestoreFlags(1);
        a.B(s.dispatch);
        a.Fix(leave);
        a.RestoreFlags(1);
        a.Put(0xe2401000 | Exit);   // sub r1,r0,#2
        a.Load(0, 60);
        a.B(s.exit);
    }

    // r0 = address, call followed by two words of Access.
    auto slow = [&](u32 helper, bool reload) {
        const u32 at = a.used;
        a.Put(0xe88d0ff0);          // stmia sp,{r4-r11}
        a.Store(3, 52);
        a.Store(12, Cycles);
        a.Store(14, Link);
        a.Put(0xe1a0100e);          // mov r1,lr
        a.Load(12, Ctx);
        a.Put(0xe1a0200d);          // mov r2,sp
        a.Put(0xe59c3000 | helper);
        a.Put(0xe12fff33);          // blx r3
        a.Load(12, Cycles);
        a.Load(3, 52);
        a.Load(2, Table);
        a.Load(14, Link);
        if (reload)
            a.Put(0xe89d0ff0);      // ldmia sp,{r4-r11}
        a.Put(0xe28ef008);          // add pc,lr,#8
        return at;
    };
    s.load = slow(CLoad, false);
    s.store = slow(CStore, false);
    // Results have to wait for the calculation in C++, everything else is read
    // from memory. See NDS::ReadMath.
    {
        constexpr u32 Div = 0x40, Sqrt = 0x41;
        const auto offset = [&](unsigned rd) {
            a.Put(0xe2400301 | rd << 12);           // sub rd,r0,#0x04000000
            a.Put(0xe2400d0a | rd << 16 | rd << 12); // sub rd,rd,#0x280
        };
        const auto base = [&](unsigned rd) {
            a.Load(rd, Ctx);
            a.Put(0xe5900000 | rd << 16 | rd << 12 | CMath);
        };
        s.math[1] = a.used;
        offset(1);
        a.Put(0xe3510000);          // cmp r1,#0
        a.Put(0x13510030);          // cmpne r1,#0x30
        a.B(s.load, 1);
        const u32 join = a.B(0);
        s.math[0] = a.used;
        offset(1);
        a.Put(0xe3510040);          // cmp r1,#0x40
        a.B(s.load, 2);
        a.Put(0xe3100003);          // tst r0,#3
        a.B(s.load, 1);
        a.Fix(join);
        base(2);
        a.Put(0xe3510020);          // cmp r1,#0x20
        const u32 low = a.B(0, 3);
        a.Put(0xe3510030);          // cmp r1,#0x30
        const u32 root = a.B(0, 0);
        a.Put(0x35d20000 | Div);    // ldrblo r0,[r2,#..]
        a.Put(0x25d20000 | Sqrt);   // ldrbhs
        a.Put(0xe3500000);          // cmp r0,#0
        const u32 pending = a.B(0, 1);
        const u32 plain = a.used;
        a.Put(0xe7920001);          // ldr r0,[r2,r1]
        const u32 done = a.used;
        a.Load(2, Table);
        a.Put(0xe28ef008);          // add pc,lr,#8
        a.Fix(root);
        a.Put(0xe1d203b0);          // ldrh r0,[r2,#0x30]
        a.Put(0xe3c00902);          // bic r0,r0,#0x8000
        a.B(done);
        a.Fix(low);
        a.Put(0xe3510000);          // cmp r1,#0
        a.B(plain, 1);
        a.Put(0xe1d210b0);          // ldrh r1,[r2]
        a.Put(0xe3c11903);          // bic r1,r1,#0xc000
        a.Put(0xe5920018);          // ldr r0,[r2,#0x18]
        a.Put(0xe592201c);          // ldr r2,[r2,#0x1c]
        a.Put(0xe1900002);          // orrs r0,r0,r2
        a.Put(0xe1a00001);          // mov r0,r1
        a.Put(0x03800901);          // orreq r0,r0,#0x4000: division by zero
        a.B(done);
        a.Fix(pending);
        a.Store(3, 52);
        a.Store(12, Cycles);
        a.Store(14, Link);
        a.Store(1, Aux);
        a.Put(0xe1a00001);          // mov r0,r1
        a.Load(3, Ctx);
        a.Put(0xe5933000 | CFinish);
        a.Put(0xe12fff33);          // blx r3
        a.Load(1, Aux);
        base(2);
        a.Load(3, 52);
        a.Load(12, Cycles);
        a.Load(14, Link);
        a.B(plain);

        s.mathStore[1] = a.used;
        offset(2);
        a.Put(0xe3520000);          // cmp r2,#0
        a.Put(0x13520030);          // cmpne r2,#0x30
        a.B(s.store, 1);
        base(0);
        a.Put(0xe18010b2);          // strh r1,[r0,r2]
        const u32 raise = a.used;
        a.Put(0xe3a01001);          // mov r1,#1
        a.Put(0xe3520020);          // cmp r2,#0x20
        a.Put(0x35c01000 | Div);    // strblo r1,[r0,#..]
        a.Put(0x25c01000 | Sqrt);   // strbhs
        a.Load(2, Table);
        a.Put(0xe28ef008);
        s.mathStore[0] = a.used;
        offset(2);
        a.Put(0xe3100003);          // tst r0,#3
        a.B(s.store, 1);
        a.Put(0xe3520010);          // cmp r2,#0x10
        a.B(s.store, 3);
        a.Put(0xe3520020);          // cmp r2,#0x20
        const u32 divide = a.B(0, 3);
        a.Put(0xe3520038);          // cmp r2,#0x38
        a.B(s.store, 3);
        a.Put(0xe3520040);          // cmp r2,#0x40
        a.B(s.store, 2);
        a.Fix(divide);
        base(0);
        a.Put(0xe7801002);          // str r1,[r0,r2]
        a.B(raise);
    }
    // A few words for the geometry engine go to the buffer of Context::gx.
    // Anything unusual is left to C++, which starts from the beginning.
    {
        s.send = a.used;
        a.Put(0xe2450301);          // sub r0,r5,#0x04000000
        a.Put(0xe2400b01);          // sub r0,r0,#0x400
        a.Put(0xe3500040);          // cmp r0,#0x40
        a.B(s.special, 2);
        a.Load(1, 48);
        a.Put(0xe0511004);          // subs r1,r1,r4: bytes
        a.B(s.special, 13);
        a.Put(0xe3510080);          // cmp r1,#128
        a.B(s.special, 8);
        a.Put(0xe1810004);          // orr r0,r1,r4
        a.Put(0xe3100003);          // tst r0,#3
        a.B(s.special, 1);
        a.Put(0xe59e0004);          // ldr r0,[lr,#4]
        a.Put(0xe1a00420);          // mov r0,r0,lsr #8: cycles per word
        a.Put(0xe0000091);          // mul r0,r1,r0
        a.Put(0xe15c0120);          // cmp r12,r0,lsr #2
        a.B(s.special, 13);
        a.Put(0xe0840001);          // add r0,r4,r1
        a.Put(0xe2400001);          // sub r0,r0,#1
        a.Put(0xe0200004);          // eor r0,r0,r4
        a.Put(0xe1b00620);          // movs r0,r0,lsr #12: same page?
        a.B(s.special, 1);
        a.Put(0xe1e00624);          // mvn r0,r4,lsr #12
        a.Put(0xe2400601);          // sub r0,r0,#1<<20
        a.Put(0xe7922100);          // ldr r2,[r2,r0,lsl #2]
        a.Put(0xe3520001);          // cmp r2,#1
        a.B(s.special, 9);
        a.Store(14, Link);
        a.Load(0, Ctx);
        a.Put(0xe5900000 | CGx);
        a.Put(0xe1a0eb00);          // mov lr,r0,lsl #22, see PushBytes
        a.Put(0xe17e0b01);          // cmn lr,r1,lsl #22
        a.Load(14, Link);
        a.B(s.special, 2);
        a.Put(0xe59ee004);          // ldr lr,[lr,#4]
        a.Put(0xe1a0e42e);          // mov lr,lr,lsr #8
        a.Put(0xe00e0e91);          // mul lr,r1,lr
        a.Put(0xe04cc12e);          // sub r12,r12,lr,lsr #2
        a.Put(0xe0822004);          // add r2,r2,r4
        a.Put(0xe0844001);          // add r4,r4,r1
        const u32 loop = a.used;
        a.Put(0xe4926004);          // ldr r6,[r2],#4
        a.Put(0xe2511004);          // subs r1,r1,#4
        a.Put(0xe4806004);          // str r6,[r0],#4
        a.B(loop, 1);
        a.Load(1, Ctx);
        a.Put(0xe5810000 | CGx);
        a.Load(14, Link);
        a.Load(1, Flags);
        a.Load(2, Table);
        a.RestoreFlags(1);
        a.Put(0xe28ef00c);          // add pc,lr,#12
    }
    // Ports of the geometry engine become packed commands in the same buffer,
    // so that the order is kept.
    {
        s.command = a.used;
        a.Put(0xe2402301);          // sub r2,r0,#0x04000000
        a.Put(0xe2422b01);          // sub r2,r2,#0x400
        a.Put(0xe3520f73);          // cmp r2,#0x1cc
        a.B(s.store, 2);
        a.Put(0xe3100003);          // tst r0,#3
        a.B(s.store, 1);
        a.Store(14, Link);
        a.Store(12, Cycles);
        const u32 table = a.Put(0xe28fe000);  // add lr,pc,#..
        a.Put(0xe7dee122);          // ldrb lr,[lr,r2,lsr #2]
        a.Load(12, Ctx);
        a.Put(0xe59c0000 | CGx);
        a.Put(0xe35e0000);          // cmp lr,#0
        a.Put(0xe2800008);          // add r0,r0,#8
        a.Put(0x13100000 | (PushBytes - 8) >> 2 | 15 << 8); // tstne r0,#PushBytes-8
        const u32 full = a.B(0, 0);
        a.Put(0xe2400008);          // sub r0,r0,#8
        a.Put(0xe1b0ef0e);          // movs lr,lr,lsl #30
        const u32 vertex = a.B(0, 0);
        a.Put(0xe1a02122);          // mov r2,r2,lsr #2
        a.Put(0x44802004);          // strmi r2,[r0],#4
        a.Put(0x24801004);          // strcs r1,[r0],#4
        const u32 done = a.used;
        a.Put(0xe58c0000 | CGx);
        a.Load(12, Cycles);
        a.Load(14, Link);
        a.Load(2, Table);
        a.Put(0xe28ef008);          // add pc,lr,#8
        // VTX_16 takes two words. The number goes in front of the first.
        a.Fix(vertex);
        a.Put(0xe59ce000 | CHalf);  // ldr lr,[r12,#..]
        a.Put(0xe59e2000);          // ldr r2,[lr]
        a.Put(0xe2322001);          // eors r2,r2,#1
        a.Put(0xe58e2000);          // str r2,[lr]
        a.Put(0x13a02023);          // movne r2,#0x23
        a.Put(0x14802004);          // strne r2,[r0],#4
        a.Put(0xe4801004);          // str r1,[r0],#4
        a.B(done);
        a.Fix(full);
        a.Put(0xe2820301);          // add r0,r2,#0x04000000
        a.Put(0xe2800b01);          // add r0,r0,#0x400
        a.Load(12, Cycles);
        a.Load(14, Link);
        a.B(s.store);
        // By command: bit 1 sends its number, bit 2 the value, bit 0 tells
        // them from the vertex. The others have more than one parameter or do
        // more than draw.
        if (!a.failed)
            a.out[table] |= (a.used - table - 2) * 4;
        constexpr auto kind = [](u32 c) -> u32 {
            if (c < 0x10)
                return 5;
            if (c == 0x11 || c == 0x15 || c == 0x41)
                return 3;
            if (c == 0x23)
                return 8;
            return c == 0x10 || (c >= 0x12 && c <= 0x14) || (c >= 0x20 && c <= 0x2b) || (c >= 0x30 && c <= 0x33) ||
                           c == 0x40
                       ? 7
                       : 0;
        };
        for (u32 c = 0; c < 0x74; c += 4)
            a.Put(kind(c) | kind(c + 1) << 8 | kind(c + 2) << 16 | kind(c + 3) << 24);
    }
    // Interrupt handlers and the scheduler of the DS library change the mode
    // all the time. User mode, FIQ and a request that is about to be taken are
    // left to C++, which starts from the beginning.
    {
        // Sets rd to the bank of the mode in "status", with the context in r2. Changes lr.
        const auto bank = [&](unsigned rd, unsigned status) {
            a.Put(0xe200e00f | status << 16);                      // and lr,status,#15
            a.Put(0xe082e10e);                                     // add lr,r2,lr,lsl #2
            a.Put(0xe59e0000 | rd << 12 | CBank);                  // ldr rd,[lr,#..]
        };
        // Set the flags to "ne" if an interrupt is requested and "status" allows it. Changes lr.
        const auto request = [&](unsigned status) {
            a.Put(0xe592e000 | CIrq);
            a.Put(0xe5dee000);                                     // ldrb lr,[lr]
            a.Put(0xe3100080 | status << 16);                      // tst status,#0x80
            a.Put(0x13a0e000);                                     // movne lr,#0
            a.Put(0xe35e0000);                                     // cmp lr,#0
        };
        // Exchange r13 and r14 with those of a bank. Changes r0, r1 and lr.
        const auto swap = [&](unsigned rb) {
            a.Put(0xe3500000 | rb << 16);                          // cmp rb,#0
            const u32 none = a.B(0, 0);
            a.Load(0, 56);
            a.Put(0xe8904002 | rb << 16);                          // ldm rb,{r1,lr}
            a.Put(0xe5803000 | rb << 16);                          // str r3,[rb]
            a.Put(0xe5800004 | rb << 16);                          // str r0,[rb,#4]
            a.Move(3, 1);
            a.Store(14, 56);
            a.Fix(none);
        };
        const u32 slow = a.used;
        a.Load(12, Cycles);
        a.Load(14, Link);
        a.B(s.special);

        s.mode = a.used;
        a.Store(14, Link);
        a.Store(12, Cycles);
        a.Load(1, Cpsr);
        a.Load(2, Ctx);
        a.Put(0xe310000e);          // tst r0,#14
        a.Put(0x1311000e);          // tstne r1,#14
        a.B(slow, 0);
        request(0);
        a.B(slow, 1);
        bank(12, 1);
        bank(2, 0);
        a.Load(14, Link);
        a.Put(0xe3c114f8);          // bic r1,r1,#0xf8000000
        a.Put(0xe3c110ff);          // bic r1,r1,#0xff
        a.Put(0xe59ee004);          // ldr lr,[lr,#4]
        a.Put(0xe31e0702);          // tst lr,#1<<19: with the flags?
        a.Load(14, Flags, 0);
        a.Put(0x11a0e000);          // movne lr,r0
        a.Put(0xe20ee4f8);          // and lr,lr,#0xf8000000
        a.Put(0xe181100e);          // orr r1,r1,lr
        a.Load(14, Link);
        a.Put(0xe20000df);          // and r0,r0,#0xdf
        a.Put(0xe3800010);          // orr r0,r0,#16
        a.Put(0xe59ee000);          // ldr lr,[lr]
        a.Put(0xe1811000);          // orr r1,r1,r0
        a.Put(0xe20ee001);          // and lr,lr,#1
        a.Put(0xe181128e);          // orr r1,r1,lr,lsl #5
        a.Store(1, Cpsr);
        a.Store(1, Flags);
        swap(12);
        swap(2);
        a.Load(1, Flags);
        a.Load(12, Cycles);
        a.Load(14, Link);
        a.Load(2, Table);
        a.RestoreFlags(1);
        a.Put(0xe28ef00c);          // add pc,lr,#12

        s.back = a.used;
        a.Store(14, Link);
        a.Store(12, Cycles);
        a.Load(1, Cpsr);
        a.Load(2, Ctx);
        bank(12, 1);
        a.Put(0xe35c0000);          // cmp r12,#0
        a.B(slow, 0);
        a.Put(0xe59c1008);          // ldr r1,[r12,#8]
        a.Put(0xe311000e);          // tst r1,#14
        a.B(slow, 0);
        request(1);
        a.B(slow, 1);
        a.Put(0xe3811010);          // orr r1,r1,#16
        a.Put(0xe3110020);          // tst r1,#32
        a.Put(0x13800001);          // orrne r0,r0,#1
        a.Put(0x03c00003);          // biceq r0,r0,#3
        a.Store(0, 60);
        a.Store(1, Cpsr);
        a.Store(1, Flags);
        bank(2, 1);
        swap(12);
        swap(2);
        a.Load(14, Link);
        a.Load(12, Cycles);
        a.Load(0, 60);
        a.Load(1, Flags);
        a.Put(0xe1dee0b8);          // ldrh lr,[lr,#8]
        a.Put(0xe04cc00e);          // sub r12,r12,lr
        a.RestoreFlags(1);
        a.B(s.dispatch);
    }
    s.loadMulti = slow(CMulti, true);
    s.storeMulti = s.loadMulti;

    // Store r1 to IME, IE or IF at address r0. Same call as a slow store,
    // which takes over when an interrupt has to be delivered.
    s.interrupt = a.used;
    a.Store(14, Link);
    a.Load(14, Ctx);
    a.Put(0xe3100010);              // tst r0,#0x10
    const u32 other = a.B(0, 1);
    a.Put(0xe59e2000 | CIme);
    a.Put(0xe2011001);              // and r1,r1,#1
    a.Put(0xe5821000);              // str r1,[r2]
    const u32 update = a.used;
    a.Put(0xe59e1000 | CIe);
    a.Put(0xe59e2000 | CIf);
    a.Put(0xe5911000);              // ldr r1,[r1]
    a.Put(0xe5922000);              // ldr r2,[r2]
    a.Put(0xe0011002);              // and r1,r1,r2
    a.Put(0xe59e2000 | CIme);
    a.Put(0xe5922000);              // ldr r2,[r2]
    a.Put(0xe3520000);              // cmp r2,#0
    a.Put(0x13510000);              // cmpne r1,#0
    a.Put(0x03a01000);              // moveq r1,#0
    a.Put(0x13a01001);              // movne r1,#1
    a.Put(0xe59e2000 | CIrq);
    a.Put(0xe5c21000);              // strb r1,[r2]
    a.Load(14, Link);
    const u32 quiet = a.B(0, 0);
    a.Load(1, Cpsr);
    a.Put(0xe3110080);              // tst r1,#0x80
    a.B(s.store, 0);
    a.Fix(quiet);
    a.Load(2, Table);
    a.Put(0xe28ef008);              // add pc,lr,#8
    a.Fix(other);
    a.Put(0xe3100004);              // tst r0,#4
    const u32 flag = a.B(0, 1);
    a.Put(0xe3110002);              // tst r1,#2: HBlank, the LCD has to know
    a.Load(14, Link, 1);
    a.B(s.store, 1);
    a.Load(14, Ctx);
    a.Put(0xe59e2000 | CIe);
    a.Put(0xe5821000);              // str r1,[r2]
    a.B(update);
    a.Fix(flag);
    a.Put(0xe3110602);              // tst r1,#1<<21: the level of the GX FIFO
    a.Load(14, Link, 1);
    a.B(s.store, 1);
    a.Put(0xe59e2000 | CIf);
    a.Put(0xe5922000);              // ldr r2,[r2]
    a.Put(0xe1c21001);              // bic r1,r2,r1
    a.Put(0xe59e2000 | CIf);
    a.Put(0xe5821000);              // str r1,[r2]
    a.B(update);

    // A block ends with a call of one of these and the address to go to. The
    // word before the call is the branch to patch.
    s.out = a.used;                 // flags dead
    a.Put(0xe35c0000);              // cmp r12,#0
    a.Put(0xe24e1008);              // sub r1,lr,#8
    a.Put(0xd3a01000 | Slice);      // movle r1,#Slice
    a.Put(0xe59e0000);              // ldr r0,[lr]
    a.B(s.exit);
    s.link = a.used;
    a.Put(0xe24e1008);
    a.Put(0xe59e0000);
    a.B(s.exit);
    s.stale = a.used;               // lr tells the block
    a.Move(0, 14);
    a.Put(0xe3a01000 | Stale);
    a.B(s.exit);
    s.slice = a.used;               // flags in r1, address three words behind
    a.RestoreFlags(1);
    a.Put(0xe59e000c);              // ldr r0,[lr,#12]
    a.Put(0xe3a01000 | Slice);
    a.B(s.exit);

    // r0 = guest address, call of the guard in lr, guest flags in the frame.
    // The helper fills the tables or replaces the call, then it runs again.
    const u32 behind = a.used;      // flags in lr, address of the call in the frame
    a.Store(14, Flags);
    a.Load(14, Link);
    const u32 known = a.B(0);
    const u32 absent = s.late = a.used;
    a.SaveFlags(1);                 // for Q
    a.Store(1, Flags);
    a.Fix(known);
    a.Store(0, Aux);
    a.Store(3, 52);
    a.Store(12, Cycles);
    a.Store(14, Link);
    a.Put(0xe1a0100e);              // mov r1,lr
    a.Load(12, Ctx);
    a.Put(0xe1a0200d);              // mov r2,sp
    a.Put(0xe59c3000 | CMiss);
    a.Put(0xe12fff33);              // blx r3
    a.Load(0, Aux);
    a.Load(1, Flags);
    a.Load(3, 52);
    a.Load(12, Cycles);
    a.Load(2, Table);
    a.Load(14, Link);
    a.RestoreFlags(1);
    a.Put(0xe24ef004);              // sub pc,lr,#4

    // The common ones fill exactly one line of the cache each.
    for (u32 flags = 0; flags < 2; ++flags) {
        const u32 miss = flags ? behind : absent;
        const auto save = [&] {
            if (flags) {
                a.Store(14, Link);
                a.SaveFlags(14);
            }
        };
        const auto restore = [&] {
            if (flags) {
                a.RestoreFlags(14);
                a.Load(14, Link);
            }
        };
        for (u32 align = 0; align < 4; ++align)
            for (u32 slot = 0; slot < 10; ++slot) {
                while (a.used & 7)
                    a.Put(0xe1a00000);
                const unsigned reg = slot ? slot + 2 : 0;
                s.guard[align][slot][flags] = a.used;
                save();
                const u32 site = EmitGuard(a, reg, true, (1u << align) - 1);
                restore();
                a.Put(0xe12fff1e);      // bx lr
                a.Fix(site);
                a.Move(0, reg);
                a.B(miss);
            }
        while (a.used & 7)
            a.Put(0xe1a00000);
        s.any[flags] = a.used;
        save();
        a.Put(0xe1a01a00);              // mov r1,r0,lsl #20
        a.Put(0xe3710301);              // cmn r1,#64<<20
        a.Put(0xe1e01620);              // mvn r1,r0,lsr #12
        a.Put(0xe7921101);              // ldr r1,[r2,r1,lsl #2]
        const u32 near = a.B(0, 2);     // bcs
        const u32 same = a.used;
        a.Put(0xe3510001);              // cmp r1,#1
        a.Put(0x23100003);              // tstcs r0,#3
        a.B(miss, 1);
        restore();
        a.Put(0xe0810000);              // add r0,r1,r0
        a.Put(0xe12fff1e);
        a.Fix(near);
        a.Store(14, Aux);
        a.Put(0xe1e0e620);              // mvn lr,r0,lsr #12
        a.Put(0xe24ee001);              // sub lr,lr,#1
        a.Put(0xe792e10e);              // ldr lr,[r2,lr,lsl #2]
        a.Put(0xe15e0001);              // cmp lr,r1
        a.Load(14, Aux);
        a.B(same, 0);
        a.B(miss);
        for (u32 n = 1; n < 17; ++n) {
            s.multi[n][flags] = a.used;
            save();
            u32 cross;
            const u32 site = EmitGuard(a, 0, true, 3, n, &cross);
            if (cross != ~0u)
                a.Fix(cross, miss);
            a.Fix(site, miss);
            restore();
            a.Put(0xe0810000);          // add r0,r1,r0
            a.Put(0xe12fff1e);
        }
    }
    s.end = a.used;
    return s;
}

// Continue at a static address. "origin" is the arena index of the first word of "a".
inline void EmitLeave(Assembler &a, const Stubs &stubs, u32 origin, u32 target, bool live, u32 cycles) {
    if (live) {
        a.SaveFlags(1);
        a.Charge(cycles, true);
        a.Put(0xdb000000 | Assembler::Offset(a.used, stubs.slice - origin)); // blle
        a.RestoreFlags(1);
        a.B(a.used + 1);
        a.BL(stubs.link - origin);
    } else {
        a.Charge(cycles, true);
        a.B(a.used + 1, 12);
        a.BL(stubs.out - origin);
    }
    a.Put(target);
}

// The stub for a load that is expected at an address of the ARM9.
inline u32 LoadStub(const Stubs &stubs, u32 addr, u32 kind) {
    if (addr - 0x04000280 < 0x40 && (kind == Access::Word || kind == Access::Half))
        return stubs.math[kind == Access::Half];
    return stubs.load;
}

// The same for a store of a register, which is wanted in r1. Zero if there is none.
inline u32 StoreStub(const Stubs &stubs, u32 addr, u32 kind) {
    if (addr - 0x04000280 < 0x40 && (kind == Access::Word || kind == Access::Half))
        return stubs.mathStore[kind == Access::Half];
    if (addr - 0x04000400 < 0x1cc && kind == Access::Word)
        return stubs.command;
    return 0;
}

// "met" is the address of the ARM9 that asks for the code, or 0.
inline void EmitSlow(Assembler &a, const Stubs &stubs, const Site &place, u32 met) {
    Site s = place;
    s.fast = s.far = false;
    if (s.exit) {
        EmitLeave(a, stubs, 0, s.pc, s.list, s.info);
        return;
    }
    const u32 back = s.at + 1 + s.words, kind = s.info >> 16 & 15, rd = s.info >> 12 & 15;
    const u32 n = s.multi ? __builtin_popcount(s.list & 0xffff) : 1;
    if (s.flags)
        a.SaveFlags(14);
    u32 cross;
    const u32 site = EmitGuard(a, s.addr, !s.load,
                               s.multi || kind == Access::Word ? 3 : kind == Access::Double ? 7
                               : kind == Access::Half || kind == Access::SHalf ? 1 : 0, n, &cross);
    if (s.flags)
        a.RestoreFlags(14);
    if (s.multi)
        a.Put(0xe0810000);          // add r0,r1,r0
    EmitAccess(a, s);
    a.B(back);
    a.Fix(site);
    if (cross != ~0u)
        a.Fix(cross);
    if (s.flags)
        a.Store(14, Flags);
    a.Move(0, s.addr);
    u32 to = s.multi ? stubs.loadMulti : s.load ? LoadStub(stubs, met, kind) : stubs.store;
    if (const u32 quick = s.multi || s.load || rd == 15 ? 0 : StoreStub(stubs, met, kind)) {
        to = quick;
        if (HostOf(rd) < 0)
            a.Load(1, rd * 4);
        else
            a.Move(1, HostOf(rd));
    }
    a.BL(to);
    a.Put(s.pc);
    a.Put(s.multi ? Access::Multi(s.info & 4095, s.list | u32(s.load) << 16) : s.info);
    if (!s.multi && s.load && rd != 15) {
        if (HostOf(rd) < 0)
            a.Store(0, rd * 4);
        else
            a.Move(HostOf(rd), 0);
        if (kind == Access::Double && HostOf(rd + 1) >= 0)
            a.Load(HostOf(rd + 1), (rd + 1) * 4);
    }
    if (s.flags) {
        a.Load(1, Flags);
        a.RestoreFlags(1);
    }
    a.B(back);
}

// --- Decoding -----------------------------------------------------------

struct Instr {
    enum Type : u8 {
        ALU, Multiply, Transfer, Exclusive, Multiple, Branch, Exchange, ReadPSR, WriteFlags, WriteControl,
        Helper, Nop, Other
    };
    u32 op;       // equivalent ARM encoding
    u32 pc;
    u32 target;   // Branch: destination with Thumb bit
    Type type;
    u8 size;      // bytes consumed
    u8 reads, writes; // NZCV as bits 3..0
    u8 live;          // flags needed after this instruction
    bool link;
    u32 Cond() const { return op >> 28; }
};

constexpr u8 N = 8, Z = 4, C = 2, V = 1;
constexpr u8 CondReads(u32 cond) {
    constexpr u8 t[16] = {Z, Z, C, C, N, N, V, V, C | Z, C | Z, N | V, N | V, N | Z | V, N | Z | V, 0, 0};
    return t[cond];
}

// Turn a Thumb instruction into an ARM one. PC operands stay r15 and are
// resolved with the Thumb rules by the emitter. Zero means no equivalent.
inline u32 FromThumb(u32 t) {
    const u32 rd = t & 7, rs = (t >> 3) & 7, rn = (t >> 6) & 7;
    const u32 imm5 = (t >> 6) & 31, r8 = (t >> 8) & 7, imm8 = t & 255;
    switch (t >> 11) {
    case 0: return 0xe1b00000 | rd << 12 | imm5 << 7 | rs;
    case 1: return 0xe1b00020 | rd << 12 | imm5 << 7 | rs;
    case 2: return 0xe1b00040 | rd << 12 | imm5 << 7 | rs;
    case 3: {
        const u32 sub = (t & 0x200) ? 0xe0500000 : 0xe0900000;
        return sub | ((t & 0x400) ? 0x02000000 : 0) | rs << 16 | rd << 12 | rn;
    }
    case 4: return 0xe3b00000 | r8 << 12 | imm8;
    case 5: return 0xe3500000 | r8 << 16 | imm8;
    case 6: return 0xe2900000 | r8 << 16 | r8 << 12 | imm8;
    case 7: return 0xe2500000 | r8 << 16 | r8 << 12 | imm8;
    case 8:
        if (t & 0x400) {
            const u32 hd = rd | ((t >> 4) & 8), hs = (t >> 3) & 15;
            switch ((t >> 8) & 3) {
            case 0: return 0xe0800000 | hd << 16 | hd << 12 | hs;
            case 1: return 0xe1500000 | hd << 16 | hs;
            case 2: return 0xe1a00000 | hd << 12 | hs;
            default: return (t & 0x80 ? 0xe12fff30 : 0xe12fff10) | hs;
            }
        }
        switch ((t >> 6) & 15) {
        case 0: return 0xe0100000 | rd << 16 | rd << 12 | rs;
        case 1: return 0xe0300000 | rd << 16 | rd << 12 | rs;
        case 2: return 0xe1b00010 | rd << 12 | rs << 8 | rd;
        case 3: return 0xe1b00030 | rd << 12 | rs << 8 | rd;
        case 4: return 0xe1b00050 | rd << 12 | rs << 8 | rd;
        case 5: return 0xe0b00000 | rd << 16 | rd << 12 | rs;
        case 6: return 0xe0d00000 | rd << 16 | rd << 12 | rs;
        case 7: return 0xe1b00070 | rd << 12 | rs << 8 | rd;
        case 8: return 0xe1100000 | rd << 16 | rs;
        case 9: return 0xe2700000 | rs << 16 | rd << 12;
        case 10: return 0xe1500000 | rd << 16 | rs;
        case 11: return 0xe1700000 | rd << 16 | rs;
        case 12: return 0xe1900000 | rd << 16 | rd << 12 | rs;
        case 13: return 0xe0100090 | rd << 16 | rd << 8 | rs;
        case 14: return 0xe1d00000 | rd << 16 | rd << 12 | rs;
        default: return 0xe1f00000 | rd << 12 | rs;
        }
    case 9: return 0xe59f0000 | r8 << 12 | imm8 << 2;
    case 10:
    case 11: {
        const u32 b = rs << 16 | rd << 12 | rn;
        switch ((t >> 9) & 7) {
        case 0: return 0xe7800000 | b;
        case 1: return 0xe18000b0 | b;
        case 2: return 0xe7c00000 | b;
        case 3: return 0xe19000d0 | b;
        case 4: return 0xe7900000 | b;
        case 5: return 0xe19000b0 | b;
        case 6: return 0xe7d00000 | b;
        default: return 0xe19000f0 | b;
        }
    }
    case 12: return 0xe5800000 | rs << 16 | rd << 12 | imm5 << 2;
    case 13: return 0xe5900000 | rs << 16 | rd << 12 | imm5 << 2;
    case 14: return 0xe5c00000 | rs << 16 | rd << 12 | imm5;
    case 15: return 0xe5d00000 | rs << 16 | rd << 12 | imm5;
    case 16: case 17: {
        const u32 off = imm5 << 1;
        return (t & 0x800 ? 0xe1d000b0 : 0xe1c000b0) | rs << 16 | rd << 12 | (off & 0xf0) << 4 | (off & 15);
    }
    case 18: return 0xe58d0000 | r8 << 12 | imm8 << 2;
    case 19: return 0xe59d0000 | r8 << 12 | imm8 << 2;
    case 20: return 0xe28f0f00 | r8 << 12 | imm8;
    case 21: return 0xe28d0f00 | r8 << 12 | imm8;
    case 22:
        if ((t & 0xff00) == 0xb000)
            return (t & 0x80 ? 0xe24ddf00 : 0xe28ddf00) | (t & 0x7f);
        if ((t & 0xfe00) == 0xb400 && (t & 0x1ff))
            return 0xe92d0000 | imm8 | (t & 0x100) << 6;
        return 0;
    case 23:
        if ((t & 0xfe00) == 0xbc00 && (t & 0x1ff))
            return 0xe8bd0000 | imm8 | (t & 0x100) << 7;
        return 0;
    case 24: return imm8 ? 0xe8a00000 | r8 << 16 | imm8 : 0;
    // The base is not written back when it is loaded.
    case 25: return imm8 ? (imm8 >> r8 & 1 ? 0xe8900000 : 0xe8b00000) | r8 << 16 | imm8 : 0;
    default: return 0;
    }
}

inline void Classify(Instr &i, bool v5) {
    const u32 op = i.op, cond = op >> 28;
    i.type = Instr::Other;
    i.link = false;
    i.writes = 0;
    i.reads = CondReads(cond);
    // System instructions behind a call: SPSR, exception return, SWI
    const auto helper = [&](u8 reads = 15) {
        i.type = Instr::Helper;
        i.reads |= reads;
    };
    if (cond == 15) {
        if (v5 && (op & 0x0e000000) == 0x0a000000) {
            i.type = Instr::Branch;
            i.link = true;
            i.target = (i.pc + 8 + (s32(op << 8) >> 6) + ((op >> 23) & 2)) | 1;
        } else if (v5 && (op & 0x0d70f000) == 0x0550f000) {
            i.type = Instr::Nop; // PLD
        }
        return;
    }
    switch ((op >> 25) & 7) {
    case 0:
        if ((op & 0x90) == 0x90) {
            if (!(op & 0x60)) {
                if (!(op & 0x01000000)) {
                    if ((op & 0x00f00000) == 0x00400000 || (op & 0x00c00000) == 0x00400000)
                        return;
                    i.type = Instr::Multiply;
                    if (op & (1 << 20))
                        i.writes = N | Z;
                }
                if ((op & 0x0fb00ff0) == 0x01000090 && (op & 0xf000) != 0xf000 && (op & 15) != 15 &&
                    ((op >> 16) & 15) != 15)
                    i.type = Instr::Exclusive;
                return;
            }
            // Halfword, signed and doubleword transfers
            if (!(op & (1 << 22)) && (op & 0xf00))
                return;
            if (!(op & (1 << 20)) && (op & 0x60) != 0x20 && (!v5 || (op & 0x1000)))
                return;
            if (!(op & (1 << 24)) && (op & (1 << 21)))
                return;
            i.type = Instr::Transfer;
            return;
        }
        [[fallthrough]];
    case 1: {
        const u32 code = (op >> 21) & 15;
        const bool s = op & (1 << 20);
        if (code >= 8 && code < 12 && !s) {
            if ((op & 0x0fffffd0) == 0x012fff10 && (v5 || !(op & 0x20))) {
                i.type = Instr::Exchange;
                i.link = op & 0x20;
            } else if ((op & 0x0fff0ff0) == 0x016f0f10 && v5 && (op & 0xf000) != 0xf000) {
                i.type = Instr::Multiply; // CLZ, same operand handling
            } else if (v5 && (op & 0x0f900090) == 0x01000080) {
                i.type = Instr::Multiply;
            } else if (v5 && (op & 0x0f900ff0) == 0x01000050) {
                i.type = Instr::Multiply; // QADD and friends
            } else if ((op & 0x0fff0fff) == 0x010f0000 && (op & 0xf000) != 0xf000) {
                i.type = Instr::ReadPSR;
                i.reads = 15;
            } else if ((op & 0x0ffffff0) == 0x0128f000 || (op & 0x0ffff000) == 0x0328f000) {
                i.type = Instr::WriteFlags;
                i.writes = 15;
            } else if ((op & 0x0ff6fff0) == 0x0120f000 && (op & 0x00010000)) {
                i.type = Instr::WriteControl;
                i.reads = 15;
                if (op & (1 << 19))
                    i.writes = 15;
            } else if ((op & 0x0ff6f000) == 0x0320f000 && (op & 0x00010000)) {
                i.type = Instr::WriteControl;
                i.reads = 15;
                if (op & (1 << 19))
                    i.writes = 15;
            } else if (((op & 0x0fff0fff) == 0x014f0000 && (op & 0xf000) != 0xf000) ||
                       (op & 0x0ff0fff0) == 0x0160f000 || (op & 0x0ff0f000) == 0x0360f000) {
                helper(0);
            }
            return;
        }
        const u32 rd = (op >> 12) & 15;
        // MOVS PC,Rm and SUBS PC,Rn,#imm return from an exception
        if (rd == 15 && s && ((op & 0x0ffffff0) == 0x01b0f000 || (op & 0x0ff0f000) == 0x0250f000)) {
            helper();
            return;
        }
        if (rd == 15 && (s || (code >= 8 && code < 12)))
            return; // exception return or TSTP
        i.type = Instr::ALU;
        const bool logical = code < 2 || code == 8 || code == 9 || code >= 12;
        const bool immediate = op & (1 << 25);
        const u32 shift = op & 0xff0;
        if (code >= 5 && code < 8)
            i.reads |= C;
        if (!immediate && (op & 0xff0) == 0x060)
            i.reads |= C;
        if (s) {
            i.writes = N | Z;
            if (!logical)
                i.writes |= C | V;
            else if (immediate ? (op & 0xf00) != 0 : shift != 0) {
                // A register shift by zero keeps the old carry.
                i.writes |= C;
                if (!immediate && (op & 0x10))
                    i.reads |= C;
            }
        }
        return;
    }
    case 2:
    case 3:
        if ((op & 0x02000010) == 0x02000010)
            return;
        if (!(op & (1 << 24)) && (op & (1 << 21)))
            return; // LDRT, STRT
        i.type = Instr::Transfer;
        if ((op & 0x02000ff0) == 0x02000060)
            i.reads |= C;
        return;
    case 4:
        // User bank transfers
        if ((op & (1 << 22)) && (op & 0x7fff) && !(op & 0x8000) && ((op >> 16) & 15) != 15) {
            const u32 rn = (op >> 16) & 15;
            if ((op & (1 << 21)) && (rn > 12 || (!(op & (1 << 20)) && (op >> rn & 1))))
                return;
            helper(0);
            return;
        }
        if ((op & (1 << 22)) || !(op & 0xffff) || ((op >> 16) & 15) == 15)
            return;
        i.type = Instr::Multiple;
        return;
    case 5:
        i.type = Instr::Branch;
        i.link = op & (1 << 24);
        i.target = i.pc + 8 + (s32(op << 8) >> 6);
        return;
    case 7:
        if (v5 && (op & 0x0fff0f10) == 0x0e070f10) {
            // Cache maintenance. Code is tracked by writes instead.
            switch (op & 0xef) {
            case 0x05: case 0x25: case 0x45: case 0x06: case 0x26: case 0x46: case 0x2a:
            case 0x4a: case 0x8a: case 0x2d: case 0x2e: case 0x4e:
                i.type = Instr::Nop;
            }
        } else if (v5 && (op & 0x0ff00f10) == 0x0e100f10 && (op & 0xf000) != 0xf000) {
            helper(0); // MRC
        } else if ((op & 0x0f000000) == 0x0f000000) {
            helper();
        }
        return;
    }
}

// --- Translation ---------------------------------------------------------

struct Block {
    enum { MaxInstr = 48, MaxWords = 1400 };
    u32 words;
    u32 bytes;      // guest code covered, starting at pc
    u32 literals;   // lowest and highest folded literal, 0 if none
    u32 literalEnd;
    u32 count;      // guest instructions
    u32 sites;      // accesses, see Translator::sites
};

// Env:
//   bool Fetch(u32 addr, bool thumb, u32 &op)   guest code, no side effects
//   bool Constant(u32 addr, u32 &value)         literal that may be folded
//   Port Find(u32 addr, u32 kind, u32 count, bool load)   device registers
//   BiosTable Service(u32 number)   see Translator::Call
//   u32 CodeCost(u32 pc, bool thumb)
//   u32 JumpCost(u32 target)
//   u32 DataCost(u32 code, u32 kind, u32 count, bool load, bool known, u32 address)
template <class Env> class Translator {
    Env &env;
    Assembler a;
    const Stubs &stubs;
    const bool v5;
    bool thumb = false;
    Instr list[Block::MaxInstr];
    u32 count = 0;
    u32 cost = 0;       // cycles before and including the current instruction
    u32 start = 0;

    struct Fix {
        enum Kind : u8 { Taken, SlowLoad, SlowStore } kind;
        u8 rd, access;
        bool flags;
        u32 site, back, cost, target, pc, list, addr;
    } fixes[Block::MaxInstr * 2];
    u32 fixCount = 0;
    struct Literal {
        u32 site, value;
    } pool[Block::MaxInstr * 4];
    u32 poolCount = 0;
    u32 litLow = ~0u, litHigh = 0;

    // Contents of guest registers. They start with the values at the time of
    // the translation, which is good enough to price an access. "sure" is
    // set when the block itself has produced the value.
    struct Known {
        u32 value;
        bool valid, sure;
        bool even; // a multiple of 4, or an earlier load would have faulted
        bool stack; // derived from the stack pointer
    } known[16];

public:
    Site sites[Block::MaxInstr];
    Translator(Env &e, u32 *out, u32 words, const Stubs &s, bool armv5)
        : env(e), a(out, words), stubs(s), v5(armv5) {}

    // The arena base equals the word index 0 of the stubs, so branches to
    // stubs are expressed relative to the word offset of this block.
    bool Run(u32 pc, bool t, u32 base, const u32 *live, Block &block) {
        thumb = t;
        start = pc;
        origin = base;
        for (int i = 0; i < 16; ++i)
            known[i] = {live ? live[i] : 0, live != nullptr, false};
        if (!Scan(pc))
            return false;
        Liveness();
        if (hook != Routine::None) {
            a.SaveFlags(1);
            a.Store(1, Flags);
            a.BL(Stub(v5 && hook == Routine::Send ? stubs.send : stubs.special));
            a.Put(pc);
            const u32 code = env.CodeCost(pc, false);
            u32 round = 4 * code + env.JumpCost(pc);
            if (hook == Routine::Card)
                round += 4 * code + 2 * env.DataCost(code, Access::Word, 1, true, true, 0x04000000);
            else if (hook == Routine::Copy16 || hook == Routine::Clear16)
                round += env.DataCost(code, Access::Half, 1, false, true, known[1].value) - code;
            if (hook == Routine::Copy16)
                round += env.DataCost(code, Access::Half, 1, true, true, known[0].value);
            a.Put(u32(hook) | round << 8);
            a.Put(u32(Action::Hook) << 16);
            for (int i = 0; i < 16; ++i)
                known[i].valid = false;
        }
        bool open = true;
        for (u32 i = 0; i < count && open; ++i) {
            const Instr &in = list[i];
            open = Emit(in, i + 1 == count);
            if (a.failed)
                return false;
        }
        if (open) {
            const Instr &last = list[count - 1];
            Leave((last.pc + last.size) | u32(thumb), last.live, false);
        }
        Flush();
        FlushPool();
        block.words = a.used;
        const Instr &last = list[count - 1];
        block.bytes = last.pc + last.size - start;
        block.literals = litLow;
        block.literalEnd = litHigh;
        block.count = count;
        block.sites = siteCount;
        return !a.failed;
    }

private:
    u32 siteCount = 0;
    u32 origin = 0; // word index of this block in the arena
    u32 Stub(u32 word) const { return word - origin; }

    bool Read(u32 pc, Instr &i) {
        i.pc = pc;
        i.target = 0;
        u32 raw;
        if (!env.Fetch(pc, thumb, raw))
            return false;
        if (!thumb) {
            i.op = raw;
            i.size = 4;
            Classify(i, v5);
            return true;
        }
        raw &= 0xffff;
        i.size = 2;
        i.link = false;
        const u32 top = raw >> 11;
        if ((raw >> 12) == 13 && ((raw >> 8) & 15) < 14) {
            i.op = ((raw >> 8) & 15) << 28 | 0x0a000000;
            i.type = Instr::Branch;
            i.reads = CondReads(i.op >> 28);
            i.writes = 0;
            i.target = (pc + 4 + (s32(raw << 24) >> 23)) | 1;
            return true;
        }
        if (top == 28) {
            i.op = 0xea000000;
            i.type = Instr::Branch;
            i.reads = i.writes = 0;
            i.target = (pc + 4 + (s32(raw << 21) >> 20)) | 1;
            return true;
        }
        if (top == 30) {
            u32 next;
            if (env.Fetch(pc + 2, true, next)) {
                next &= 0xffff;
                const u32 dest = pc + 4 + (s32(raw << 21) >> 9) + ((next & 0x7ff) << 1);
                if ((next >> 11) == 31 || ((next >> 11) == 29 && v5 && !(next & 1))) {
                    i.op = 0xeb000000;
                    i.type = Instr::Branch;
                    i.reads = i.writes = 0;
                    i.size = 4;
                    i.link = true;
                    i.target = (next >> 11) == 31 ? dest | 1 : dest & ~3u;
                    return true;
                }
            }
        }
        i.op = (raw & 0xff00) == 0xdf00 ? 0xef000000 | (raw & 255) : FromThumb(raw);
        if (!i.op) {
            i.op = 0xe7f000f0; // undefined, left to the interpreter
            i.type = Instr::Other;
            i.reads = i.writes = 0;
            return true;
        }
        Classify(i, v5);
        if ((raw & 0xff87) == 0x4787 || (i.type == Instr::Exchange && (raw & 0x7)))
            i.type = Instr::Other;
        return true;
    }

    static bool WritesPC(const Instr &i) {
        switch (i.type) {
        case Instr::ALU: {
            const u32 code = (i.op >> 21) & 15;
            return ((i.op >> 12) & 15) == 15 && !(code >= 8 && code < 12);
        }
        case Instr::Transfer:
            return (i.op & (1 << 20)) && ((i.op >> 12) & 15) == 15;
        case Instr::Multiple:
            return (i.op & 0x108000) == 0x108000;
        case Instr::Exchange:
            return true;
        default:
            return false;
        }
    }
    // The helper goes somewhere else instead of returning.
    static bool Jumps(const Instr &i) {
        return i.type == Instr::Helper &&
               ((i.op & 0x0f000000) == 0x0f000000 || ((i.op & 0x0c10f000) == 0x0010f000));
    }
    static bool Ends(const Instr &i) {
        if (i.type == Instr::Other || i.type == Instr::WriteControl)
            return true;
        if (i.type == Instr::Helper)
            return Jumps(i);
        if (i.type == Instr::Branch)
            return i.op >> 28 >= 14 || i.link;
        return WritesPC(i) && i.op >> 28 == 14;
    }

    Routine hook = Routine::None;
    Routine At(u32 pc) {
        return thumb ? Routine::None : Recognize(pc, [this](u32 at, u32 &op) { return env.Fetch(at, false, op); });
    }
    bool Scan(u32 pc) {
        const u32 page = pc >> 12;
        hook = At(pc);
        while (count < Block::MaxInstr && pc >> 12 == page) {
            Instr &i = list[count];
            if (!Read(pc, i))
                break;
            if (((pc + i.size - 1) >> 12) != page) {
                i.type = Instr::Other;
                i.reads = i.writes = 0;
            }
            ++count;
            pc += i.size;
            if (Ends(i) || At(pc) != Routine::None)
                break;
        }
        return count;
    }

    // Flags the code at a branch target reads before it writes them. A called
    // function never gets any, but some return them, like the comparisons of
    // floating point numbers.
    u8 Needs(u32 target) {
        const bool was = thumb;
        thumb = target & 1;
        u8 need = 0, open = 15;
        u32 pc = target & ~1u;
        for (int n = 0; n < 16 && open; ++n) {
            Instr i;
            if (!Read(pc, i) || i.type == Instr::Other) {
                need |= open;
                open = 0;
                break;
            }
            need |= i.reads & open;
            if (i.op >> 28 == 14)
                open &= ~i.writes;
            pc += i.size;
            if (i.type == Instr::Branch && i.op >> 28 >= 14) {
                if (i.link) {
                    open = 0;
                    break;
                }
                pc = i.target & ~1u;
                continue;
            }
            if (i.type == Instr::Branch || WritesPC(i)) {
                need |= open;
                open = 0;
            }
        }
        thumb = was;
        return need | open;
    }

    void Liveness() {
        const Instr &last = list[count - 1];
        u8 live = 15;
        if (last.type == Instr::Branch)
            live = last.op >> 28 >= 14 ? 0 : Needs((last.pc + last.size) | u32(thumb));
        else if (!Ends(last))
            live = Needs((last.pc + last.size) | u32(thumb));
        for (u32 n = count; n--;) {
            Instr &i = list[n];
            if (i.type == Instr::Branch)
                live |= i.link ? 0 : Needs(i.target);
            else if (WritesPC(i))
                live = 15;
            i.live = live;
            if (i.op >> 28 == 14)
                live &= ~i.writes;
            live |= i.reads;
        }
    }

    // --- operands ---
    u32 PC(const Instr &i) const { return i.pc + (thumb ? 4 : 8); }
    void Constant(unsigned host, u32 value, u32 cond = 14) {
        u32 enc;
        if (Assembler::Immediate(value, enc)) {
            a.Put(cond << 28 | 0x03a00000 | host << 12 | enc);
        } else if (Assembler::Immediate(~value, enc)) {
            a.Put(cond << 28 | 0x03e00000 | host << 12 | enc);
        } else {
            if (poolCount == sizeof(pool) / sizeof(pool[0])) {
                a.failed = true;
                return;
            }
            pool[poolCount++] = {a.Put(cond << 28 | 0x059f0000 | host << 12), value};
        }
    }
    void FlushPool() {
        const u32 first = a.used;
        u32 placed = 0;
        for (u32 n = 0; n < poolCount && !a.failed; ++n) {
            u32 slot = placed;
            for (u32 k = 0; k < placed; ++k)
                if (a.out[first + k] == pool[n].value) {
                    slot = k;
                    break;
                }
            if (slot == placed) {
                a.Put(pool[n].value);
                ++placed;
            }
            const u32 distance = (first + slot - pool[n].site - 2) * 4;
            if (distance > 4095)
                a.failed = true;
            else
                a.out[pool[n].site] |= 0x00800000 | distance;
        }
        poolCount = 0;
    }
    // Host register holding a guest register, loading it if necessary.
    unsigned Use(const Instr &i, unsigned g, unsigned scratch, u32 pcBias = 0) {
        if (g == 15) {
            Constant(scratch, PC(i) + pcBias);
            return scratch;
        }
        const int h = HostOf(g);
        if (h >= 0)
            return h;
        a.Load(scratch, g * 4);
        return scratch;
    }
    static unsigned Dest(unsigned g, unsigned scratch) {
        const int h = HostOf(g);
        return h >= 0 ? h : scratch;
    }
    void Commit(unsigned g, unsigned host, u32 cond = 14) {
        const int h = HostOf(g);
        if (h < 0)
            a.Store(host, g * 4, cond);
        else
            a.Move(h, host, cond);
    }
    // The old value stays as a guess for the price of accesses.
    void Forget(u32 g) { known[g] = {.value = known[g].value}; }
    bool Stack(u32 g) const { return g == 13 || known[g].stack; }
    // The value is a multiple of 4, and no other access has to show it.
    bool Aligned(u32 g) const { return g == 13 || g == 15 || (known[g].sure && !(known[g].value & 3)); }
    bool Even(u32 g) const { return Aligned(g) || known[g].even; }
    // The second operand of an ALU instruction or a word access
    bool EvenOffset(u32 op, bool immediate, u32 value) const {
        if (immediate)
            return !(value & 3);
        return !(op & 0x70) && ((op >> 7 & 31) >= 2 || (!(op >> 7 & 31) && Even(op & 15)));
    }

    // --- control flow ---
    void Charge(u32 n, bool flags) { a.Charge(n, flags); }

    // Continue at a static address. All cycles up to here are in "cost".
    void Leave(u32 target, u8 live, bool idle, u32 cycles = 0) {
        const u32 total = cost + cycles;
        if (idle) {
            // Nothing can change before the end of the slice.
            Charge(total, false);
            Constant(0, target);
            a.Put(0xe3a01000 | Idle);
            a.B(Stub(stubs.exit));
            return;
        }
        EmitLeave(a, stubs, origin, target, live, total);
    }
    // r0 = target with Thumb bit
    void LeaveIndirect() {
        Charge(cost, false);
        a.B(Stub(stubs.dispatch));
    }

    // Same test as the upstream recompiler: a backward loop that only
    // reads memory and never feeds its own inputs.
    bool IdleLoop(u32 target, u32 at) const {
        const u32 pc = target & ~1u;
        u32 first = 0;
        while (first <= at && list[first].pc != pc)
            ++first;
        if (first > at || (target & 1) != u32(thumb))
            return false;
        u32 written = 0, blocked = 0;
        u8 flags = 0;
        for (u32 n = first; n < at; ++n) {
            const Instr &i = list[n];
            u32 in = 0, out = 0;
            switch (i.type) {
            case Instr::Nop: break;
            case Instr::ALU: {
                const u32 code = (i.op >> 21) & 15;
                if (code != 13 && code != 15)
                    in |= 1u << ((i.op >> 16) & 15);
                if (!(i.op & (1 << 25))) {
                    in |= 1u << (i.op & 15);
                    if (i.op & 0x10)
                        in |= 1u << ((i.op >> 8) & 15);
                }
                if (!(code >= 8 && code < 12))
                    out |= 1u << ((i.op >> 12) & 15);
                break;
            }
            case Instr::Transfer:
                if (!(i.op & (1 << 20)) || !(i.op & (1 << 24)) || (i.op & (1 << 21)))
                    return false;
                in |= 1u << ((i.op >> 16) & 15);
                if ((i.op & 0x02000000) || !(i.op & 0x0e400000))
                    in |= 1u << (i.op & 15);
                out |= 1u << ((i.op >> 12) & 15);
                break;
            default:
                return false;
            }
            if (i.reads & ~flags)
                return false;
            if (i.op >> 28 == 14)
                flags |= i.writes;
            else
                in |= out; // a skipped write keeps the old value
            in &= 0x7fff;
            blocked |= in & ~written;
            if (out & (blocked | 0x8000))
                return false;
            written |= out;
        }
        return true;
    }

    // Code emitted out of line at the end of the block.
    void Flush() {
        for (u32 n = 0; n < fixCount && !a.failed; ++n) {
            const Fix f = fixes[n];
            a.Fix(f.site);
            if (f.kind == Fix::Taken && !f.access) {
                Site &s = sites[siteCount++];
                s = {};
                s.at = origin + a.BL(Stub(stubs.late));
                s.exit = true;
                s.branch = origin + f.site;
                s.pc = f.target;
                s.info = f.cost;
                s.list = f.list;
                continue;
            }
            if (f.kind == Fix::Taken) {
                const u32 saved = cost;
                cost = f.cost;
                Leave(f.target, f.list, f.access);
                cost = saved;
                continue;
            }
            if (f.flags)
                a.Store(1, Flags);
            a.Move(0, f.addr);
            u32 to = f.kind == Fix::SlowLoad ? LoadStub(stubs, f.target, f.access) : stubs.store;
            if (const u32 quick = f.kind == Fix::SlowLoad || f.rd == 15 ? 0 : StoreStub(stubs, f.target, f.access)) {
                to = quick;
                if (HostOf(f.rd) < 0)
                    a.Load(1, f.rd * 4);
                else
                    a.Move(1, HostOf(f.rd));
            }
            a.BL(Stub(to));
            a.Put(f.pc | u32(thumb));
            a.Put(Access::Pack(f.cost, f.rd, f.access) | f.list << 20);
            if (f.kind == Fix::SlowLoad && f.rd != 15) {
                Commit(f.rd, 0);
                if (f.access == Access::Double) {
                    const int h = HostOf(f.rd + 1);
                    if (h >= 0)
                        a.Load(h, (f.rd + 1) * 4);
                }
            }
            if (f.flags) {
                a.Load(1, Flags);
                a.RestoreFlags(1);
            }
            a.B(f.back);
        }
        fixCount = 0;
    }

    // --- instructions ---
    bool Emit(const Instr &i, bool last) {
        const u32 code = env.CodeCost(i.pc, thumb) + (i.size == 4 && thumb ? env.CodeCost(i.pc + 2, true) : 0);
        switch (i.type) {
        case Instr::Nop:
            cost += code + (i.op >> 28 == 15 ? 0 : 2);
            return true;
        case Instr::ALU:
            cost += code + (!(i.op & (1 << 25)) && (i.op & 0x10) ? 1 : 0);
            return ALU(i);
        case Instr::Multiply:
            cost += code + ((i.op & 0x0f0000f0) == 0x90 ? 3 : 0);
            Multiply(i);
            return true;
        case Instr::Transfer:
            return Transfer(i, code);
        case Instr::Exclusive:
            Exclusive(i, code);
            return true;
        case Instr::Multiple:
            return Multiple(i, code);
        case Instr::Branch:
            cost += code;
            return Branch(i, last);
        case Instr::Exchange:
            cost += code;
            return Exchange(i);
        case Instr::ReadPSR: {
            cost += code;
            const unsigned rd = (i.op >> 12) & 15, h = Dest(rd, 0);
            const u32 skip = Skip(i);
            a.SaveFlags(0);
            a.Load(1, Cpsr);
            a.Put(0xe20004f8);          // and r0,r0,#0xf8000000
            a.Put(0xe3c114f8);          // bic r1,r1,#0xf8000000
            a.Put(0xe3c11020);          // bic r1,r1,#32: only valid at the block entry
            a.Put(0xe1800001 | h << 12);// orr h,r0,r1
            Commit(rd, h);
            Forget(rd);
            Join(skip);
            return true;
        }
        case Instr::WriteFlags: {
            cost += code;
            if (i.op & (1 << 25)) {
                a.Put(i.op);
            } else {
                const unsigned rm = Use(i, i.op & 15, 0);
                a.Put((i.op & ~15u) | rm);
            }
            return true;
        }
        case Instr::WriteControl:
            cost += code;
            Control(i);
            return false;
        case Instr::Helper: {
            cost += code;
            const u32 regs = i.op & 0x7fff;
            if ((i.op & 0x0e000000) == 0x08000000) {
                for (u32 m = regs; m; m &= m - 1)
                    ++cost;
                if (i.op & (1 << 20))
                    for (u32 g = 0; g < 15; ++g)
                        if (regs >> g & 1)
                            Forget(g);
                if (i.op & (1 << 21))
                    Forget((i.op >> 16) & 15);
            } else {
                Forget((i.op >> 12) & 15);
            }
            u32 value;
            if (ActionOf(i.op) == Action::Coprocessor && env.System(i.op, value)) {
                const unsigned rd = (i.op >> 12) & 15, h = Dest(rd, 0);
                Constant(h, value, i.op >> 28);
                Commit(rd, h, i.op >> 28);
                known[rd] = {value, i.op >> 28 == 14, i.op >> 28 == 14};
                return true;
            }
            const u32 skip = Skip(i);
            a.SaveFlags(1);
            a.Store(1, Flags);
            switch (ActionOf(i.op)) {
            case Action::ReadSaved:
            case Action::WriteSaved:
                Saved(i);
                break;
            case Action::Call:
                Call(i);
                break;
            case Action::Return: {
                const bool same = (i.op & 0x0fffffff) == 0x01b0f00e; // movs pc,lr
                if (same || (i.op & 0x0fffffff) == 0x025ef004) {      // subs pc,lr,#4
                    a.Load(0, 14 * 4);
                    if (!same)
                        a.Put(0xe2400004);
                    Special(i, stubs.back);
                    break;
                }
                Special(i);
                break;
            }
            default:
                Special(i);
            }
            Join(skip);
            if (!Jumps(i))
                return true;
            if (skip != ~0u)
                Leave((i.pc + i.size) | u32(thumb), 15, false);
            return false;
        }
        default:
            // Executed by the interpreter, which also charges it.
            if (cost)
                Charge(cost, false);
            Constant(0, i.pc | u32(thumb));
            a.Put(0xe3a01000 | Interpret);
            a.B(Stub(stubs.exit));
            return false;
        }
    }

    u32 Skip(const Instr &i) {
        return i.op >> 28 == 14 ? ~0u : a.B(0, (i.op >> 28) ^ 1);
    }
    void Join(u32 site) {
        if (site != ~0u)
            a.Fix(site);
    }

    void Special(const Instr &i) { Special(i, stubs.special); }
    void Special(const Instr &i, u32 stub) {
        a.BL(Stub(stub));
        a.Put(i.pc | u32(thumb));
        a.Put(i.op);
        a.Put(cost | u32(ActionOf(i.op)) << 16);
    }

    unsigned Operand(const Instr &i) {
        if (!(i.op & (1 << 25)))
            return Use(i, i.op & 15, 0);
        const u32 rot = (i.op >> 7) & 30, imm = i.op & 255;
        Constant(0, rot ? imm >> rot | imm << (32 - rot) : imm);
        return 0;
    }
    // MRS and MSR of the SPSR. The flags are in the frame.
    void Saved(const Instr &i) {
        const bool read = ActionOf(i.op) == Action::ReadSaved;
        const u32 rd = (i.op >> 12) & 15, fields = (i.op >> 16) & 15;
        if (read ? rd == 15 : fields != 15 && fields != 9) {
            Special(i);
            return;
        }
        a.Load(1, Ctx);
        a.Load(0, Cpsr);
        a.Put(0xe200000f);              // and r0,r0,#15
        a.Put(0xe0811100);              // add r1,r1,r0,lsl #2
        a.Put(0xe5911000 | CBank);      // ldr r1,[r1,#..]
        a.Put(0xe3510000);              // cmp r1,#0
        const u32 none = a.B(0, 0);
        if (read) {
            const unsigned h = Dest(rd, 0);
            a.Put(0xe5910008 | h << 12);
            Commit(rd, h);
        } else {
            const unsigned v = Operand(i);
            if (fields == 15) {
                a.Put(0xe380e010 | v << 16);    // orr lr,v,#16
            } else {
                a.Put(0xe591e008);              // ldr lr,[r1,#8]
                a.Put(0xe02ee000 | v);          // eor lr,lr,v
                a.Put(0xe3cee0ff);              // bic lr,lr,#0xff
                a.Put(0xe3cee4ff);              // bic lr,lr,#0xff000000
                a.Put(0xe02ee000 | v);
                a.Put(0xe38ee010);              // orr lr,lr,#16
            }
            a.Put(0xe581e008);                  // str lr,[r1,#8]
        }
        if (i.live) {
            a.Load(1, Flags);
            a.RestoreFlags(1);
        }
        const u32 over = a.B(0);
        a.Fix(none);
        Special(i);
        a.Fix(over);
    }
    // SWI. Sound drivers use two tables of the ARM7 BIOS for every channel.
    void Call(const Instr &i) {
        const BiosTable t = env.Service(thumb ? i.op & 255 : i.op >> 16 & 255);
        if (t.size) {
            u32 enc = 0;
            Assembler::Immediate(t.size, enc);
            a.Put(0xe3500000 | HostOf(0) << 16 | enc); // cmp r0,#size
            const u32 other = a.B(0, 2);
            Constant(1, t.host);
            if (t.half) {
                a.Put(0xe0811080 | HostOf(0));          // add r1,r1,r0,lsl #1
                a.Put(0xe1d100b0 | HostOf(0) << 12);
            } else {
                a.Put(0xe7d10000 | HostOf(0) << 12 | HostOf(0));
            }
            Constant(HostOf(1), t.base);
            a.Load(1, Flags);
            a.RestoreFlags(1);
            Leave((i.pc + i.size) | u32(thumb), 15, false, t.cost);
            a.Fix(other);
        }
        Special(i);
    }

    // MSR CPSR_c without a mode change only touches the interrupt masks.
    void Control(const Instr &i) {
        const u32 next = (i.pc + i.size) | u32(thumb);
        const u32 skip = Skip(i);
        a.SaveFlags(1);
        a.Store(1, Flags);
        const unsigned src = Operand(i);
        a.Load(14, Cpsr);
        a.Put(0xe020100e | src << 16);  // eor r1,src,lr
        a.Put(0xe311000f);              // tst r1,#15
        // User mode ignores the write, a mode switch needs the banks.
        const u32 other = a.B(0, 1);
        a.Put(0xe31e000f);              // tst lr,#15
        const u32 user = a.B(0, 0);
        a.Put(0xe20110c0);              // and r1,r1,#0xc0
        a.Put(0xe02ee001);              // eor lr,lr,r1
        a.Store(14, Cpsr);
        const auto flags = [&] {
            if (i.op & (1 << 19)) {
                a.RestoreFlags(src);
            } else {
                a.Load(1, Flags);
                a.RestoreFlags(1);
            }
        };
        // A request that has just been unmasked is taken right away.
        a.Put(0xe31e0080);              // tst lr,#0x80
        a.Load(1, Ctx, 0);
        a.Put(0x05911000 | CIrq);       // ldreq r1,[r1,#irq]
        a.Put(0x05d11000);              // ldrbeq r1,[r1]
        a.Put(0x03510000);              // cmpeq r1,#0
        const u32 pending = a.B(0, 1);
        const u32 masked = a.used;
        flags();
        Leave(next, 15, false);
        a.Fix(pending);
        a.Put(0xe31e0080);
        a.B(masked, 1);
        flags();
        Charge(cost, false);
        Constant(0, next);
        a.Put(0xe3a01000 | CheckIRQ);
        a.B(Stub(stubs.exit));
        a.Fix(other);
        a.Fix(user);
        a.Move(0, src);
        Special(i, i.op & (3 << 17) ? stubs.special : stubs.mode);
        Join(skip);
        Leave(next, 15, false);
    }

    bool ALU(const Instr &i) {
        const u32 op = i.op, code = (op >> 21) & 15;
        const unsigned rd = (op >> 12) & 15, rn = (op >> 16) & 15;
        const bool immediate = op & (1 << 25), test = code >= 8 && code < 12;
        const bool unary = code == 13 || code == 15;
        const bool shifted = !immediate && (op & 0x10);
        const u32 cond = op >> 28;
        const bool s = op & (1 << 20);
        // Values that only depend on constants
        if (!s && !test && immediate && (unary || rn == 15 || known[rn].valid)) {
            const u32 rot = (op >> 7) & 30, v = op & 255;
            const u32 imm = rot ? v >> rot | v << (32 - rot) : v;
            // Thumb ADR aligns the PC
            const u32 left = rn == 15 ? (thumb ? PC(i) & ~3u : PC(i)) : known[rn].value;
            u32 value = 0;
            bool ok = true;
            switch (code) {
            case 2: value = left - imm; break;
            case 4: value = left + imm; break;
            case 13: value = imm; break;
            case 15: value = ~imm; break;
            default: ok = false;
            }
            if (ok && (rn == 15 || unary) && rd != 15) {
                const unsigned h = Dest(rd, 0);
                Constant(h, value, cond);
                Commit(rd, h, cond);
                known[rd] = {value, cond == 14, cond == 14};
                return true;
            }
            if (ok && rd != 15 && cond == 14) {
                const bool sure = known[rn].sure, even = Even(rn) && !(imm & 3) && code != 13, stack = Stack(rn);
                Plain(i);
                known[rd] = {value, true, sure, even, stack};
                return true;
            }
        }
        if (code == 13 && !s && !immediate && !(op & 0xff0) && rd != 15 && cond == 14) {
            Known k = (op & 15) == 15 ? Known{PC(i), true, true} : known[op & 15];
            k.stack = Stack(op & 15);
            Plain(i);
            known[rd] = k;
            return true;
        }
        if (rd == 15 && !test) {
            const u32 skip = Skip(i);
            const unsigned n = unary ? 0 : Use(i, rn, 0, shifted ? 4 : 0);
            u32 word = (op & 0x0ff00fff) | AL | n << 16;
            if (!immediate) {
                const unsigned m = Use(i, op & 15, 1, shifted ? 4 : 0);
                word = (word & ~15u) | m;
                if (shifted)
                    word = (word & ~0xf00u) | Use(i, (op >> 8) & 15, 14) << 8;
            }
            a.Put(word);
            if (thumb)
                a.Put(0xe3800001);      // orr r0,r0,#1
            else
                a.Put(0xe3c00003);      // bic r0,r0,#3
            cost += env.JumpCost(i.pc);
            LeaveIndirect();
            cost -= env.JumpCost(i.pc);
            Join(skip);
            return skip != ~0u;
        }
        const u32 rot = op >> 7 & 30, v = op & 255;
        const bool even = cond == 14 && (code == 2 || code == 4) && Even(rn) &&
                          EvenOffset(op, immediate, rot ? v >> rot | v << (32 - rot) : v);
        const bool stack = cond == 14 && (code == 2 || code == 4) && Stack(rn);
        Plain(i);
        if (!test) {
            Forget(rd);
            known[rd].even = even;
            known[rd].stack = stack;
        }
        return true;
    }
    void Plain(const Instr &i) {
        const u32 code = (i.op >> 21) & 15;
        u32 op = i.op, cond = op >> 28, skip = ~0u;
        // The commit of a frame register must not see the new flags.
        if (cond != 14 && i.writes && !(code >= 8 && code < 12) && HostOf((op >> 12) & 15) < 0) {
            skip = Skip(i);
            cond = 14;
            op = (op & 0x0fffffff) | AL;
        }
        const unsigned rd = (op >> 12) & 15, rn = (op >> 16) & 15;
        const bool immediate = op & (1 << 25), test = code >= 8 && code < 12;
        const bool unary = code == 13 || code == 15;
        const bool shifted = !immediate && (op & 0x10);
        u32 word = op & 0xfff00fff;
        if (!unary)
            word |= Use(i, rn, 0, shifted ? 4 : 0) << 16;
        if (!immediate) {
            word = (word & ~15u) | Use(i, op & 15, 1, shifted ? 4 : 0);
            if (shifted)
                word = (word & ~0xf00u) | Use(i, (op >> 8) & 15, 14) << 8;
        }
        const unsigned h = test ? 0 : Dest(rd, 0);
        a.Put(word | h << 12);
        if (!test)
            Commit(rd, h, cond);
        Join(skip);
    }

    void Multiply(const Instr &i) {
        u32 op = i.op, cond = op >> 28, skip = ~0u;
        if (cond != 14 && i.writes) {
            skip = Skip(i);
            cond = 14;
            op = (op & 0x0fffffff) | AL;
        }
        // Operand fields: position, read, written
        struct Field {
            u8 at;
            bool in, out;
        } f[4];
        u32 n = 0;
        if ((op & 0x0fff0ff0) == 0x016f0f10) { // CLZ
            f[n++] = {0, true, false};
            f[n++] = {12, false, true};
        } else if ((op & 0x0f900ff0) == 0x01000050) { // QADD...
            f[n++] = {0, true, false};
            f[n++] = {16, true, false};
            f[n++] = {12, false, true};
        } else {
            const u32 kind = (op >> 21) & 15;
            bool wide, accumulate;
            if ((op & 0xf0) == 0x90) {
                wide = kind >= 4;
                accumulate = kind & 1;
            } else {
                wide = kind == 10;
                accumulate = kind == 8 || (kind == 9 && !(op & 0x20)) || wide;
            }
            f[n++] = {0, true, false};
            f[n++] = {8, true, false};
            if (wide) {
                f[n++] = {12, accumulate, true};
                f[n++] = {16, accumulate, true};
            } else {
                if (accumulate)
                    f[n++] = {12, true, false};
                f[n++] = {16, false, true};
            }
        }
        // Give each distinct unpinned register one scratch register.
        static constexpr u8 scratch[3] = {0, 1, 14};
        u8 guest[4], host[4];
        u32 names = 0, spill = 0;
        u32 word = op;
        for (u32 k = 0; k < n; ++k) {
            const unsigned g = (op >> f[k].at) & 15;
            unsigned h;
            const int fixed = g == 15 ? -1 : HostOf(g);
            if (fixed >= 0) {
                h = fixed;
            } else {
                u32 j = 0;
                while (j < names && guest[j] != g)
                    ++j;
                if (j == names) {
                    if (names == 3) {
                        // Four spilled operands: borrow the cycle counter.
                        a.Store(12, Cycles);
                        spill = 1;
                    }
                    guest[names] = g;
                    host[names] = names == 3 ? 12 : scratch[names];
                    ++names;
                    if (g == 15)
                        Constant(host[j], PC(i));
                    else
                        a.Load(host[j], g * 4);
                }
                h = host[j];
            }
            word = (word & ~(15u << f[k].at)) | h << f[k].at;
        }
        a.Put(word);
        for (u32 k = 0; k < n; ++k)
            if (f[k].out) {
                const unsigned g = (op >> f[k].at) & 15;
                Forget(g);
                if (g != 15)
                    Commit(g, (word >> f[k].at) & 15, cond);
            }
        if (spill)
            a.Load(12, Cycles);
        Join(skip);
    }

    // Look up the page of a store to the address in "addr". Leaves the host
    // bias in lr. Condition flags are preserved in r1 if the guest needs them.
    u32 Guard(unsigned addr, u32 align, bool flags) {
        if (flags)
            a.SaveFlags(1);
        a.Put(0xe1e0e620 | addr);       // mvn lr,addr,lsr #12
        a.Put(0xe792e10e);              // ldr lr,[r2,lr,lsl #2]
        a.Put(0xe35e0001);              // cmp lr,#1
        u32 site;
        if (align) {
            a.Put(0x23100000 | addr << 16 | align); // tstcs addr,#align
            site = a.B(0, 1);
        } else {
            site = a.B(0, 3);
        }
        if (flags)
            a.RestoreFlags(1);
        return site;
    }
    Fix &Slow(typename Fix::Kind kind, u32 site, const Instr &i, bool flags) {
        Fix &f = fixes[fixCount++];
        f = {};
        f.kind = kind;
        f.site = site;
        f.pc = i.pc;
        f.flags = flags;
        f.cost = cost;
        return f;
    }

    bool Transfer(const Instr &i, u32 code) {
        const u32 op = i.op;
        const bool half = !(op & 0x04000000);
        const bool pre = op & (1 << 24), up = op & (1 << 23), wb = !pre || (op & (1 << 21));
        const unsigned rn = (op >> 16) & 15, rd = (op >> 12) & 15;
        bool load = op & (1 << 20);
        u32 kind;
        if (!half)
            kind = op & (1 << 22) ? Access::Byte : Access::Word;
        else if (load)
            kind = (op & 0x60) == 0x20 ? Access::Half : (op & 0x60) == 0x40 ? Access::SByte : Access::SHalf;
        else {
            kind = (op & 0x60) == 0x20 ? Access::Half : Access::Double;
            load = (op & 0x60) == 0x40;
        }
        const bool immediate = half ? op & (1 << 22) : !(op & (1 << 25));
        const u32 imm = half ? (op & 15) | ((op >> 4) & 0xf0) : op & 0xfff;
        // Rare forms go through the interpreter.
        if ((wb && (rn == 15 || (!load && rd == rn))) || (rd == 15 && (kind != Access::Word)) ||
            (rd == 15 && !load) || (kind == Access::Double && (wb && (rn == rd || rn == rd + 1))) ||
            (kind == Access::Double && rd == 14)) {
            return Fallback(i);
        }
        // The base and offset may be known, which prices the access.
        u32 where = 0;
        bool sure = false;
        if (rn == 15 || known[rn].valid) {
            where = rn == 15 ? (thumb ? PC(i) & ~3u : PC(i)) : known[rn].value;
            if (immediate) {
                sure = true;
                if (pre)
                    where += up ? imm : -imm;
            } else {
                sure = (where >> 24) >= 2; // the region is close enough
            }
        }
        const u32 before = cost;
        cost += code; // slow helper sees the time of the access
        const u32 price = env.DataCost(code, kind, kind == Access::Double ? 2 : 1, load, sure, where);

        u32 value;
        if (load && rn == 15 && immediate && pre && kind == Access::Word && rd != 15 &&
            env.Constant(where, value)) {
            if (where < litLow)
                litLow = where;
            if (where + 4 > litHigh)
                litHigh = where + 4;
            const unsigned h = Dest(rd, 0);
            Constant(h, value, op >> 28);
            Commit(rd, h, op >> 28);
            known[rd] = {value, op >> 28 == 14, op >> 28 == 14};
            cost = before + price;
            return true;
        }

        if (immediate && !wb && rd != 15 && rn != 15 && known[rn].valid && where >> 24 == 4)
            if (Device(i, env.Find(where, kind, 1, load), known[rn].sure, where, imm ? (up ? imm : -imm) : 0,
                       load, kind)) {
                cost = before + price;
                return true;
            }

        const u32 skip = Skip(i);
        // Effective address
        unsigned addr;
        const int pinned = rn == 15 ? -1 : HostOf(rn);
        const unsigned base = rn == 15 ? 0 : Use(i, rn, 0);
        if (rn == 15) {
            Constant(0, thumb ? PC(i) & ~3u : PC(i));
        }
        auto offset = [&](unsigned dst, unsigned from) {
            if (immediate) {
                Add(dst, from, up ? imm : -imm);
            } else {
                const unsigned m = Use(i, op & 15, 14);
                a.Put((up ? 0xe0800000 : 0xe0400000) | from << 16 | dst << 12 | (half ? 0 : op & 0xfe0) | m);
            }
        };
        const bool shift = immediate && !imm;
        const bool evenOffset = EvenOffset(half && !immediate ? op & 15 : op, immediate, imm);
        const bool evenAccess = !pre || evenOffset, even = Even(rn);
        const bool unsure = !(even && evenAccess);
        if (!wb) {
            addr = base;
            if (!shift) {
                offset(0, base);
                addr = 0;
            }
        } else if (pre) {
            const unsigned dst = pinned >= 0 ? pinned : 0;
            offset(dst, base);
            if (pinned < 0)
                a.Store(0, rn * 4);
            addr = dst;
            // The load may replace the base before the access.
            if (load && rd == rn && pinned >= 0) {
                a.Move(0, addr);
                addr = 0;
            }
        } else {
            a.Move(0, base);
            addr = 0;
            if (pinned >= 0) {
                offset(pinned, pinned);
            } else {
                offset(1, 0);
                a.Store(1, rn * 4);
            }
        }
        if (wb && op >> 28 == 14 && known[rn].valid && immediate)
            known[rn].value += up ? imm : -imm;
        else if (wb)
            Forget(rn);
        const u32 align = kind == Access::Word ? 2 : kind == Access::Double ? 3
                          : kind == Access::Half || kind == Access::SHalf ? 1 : 0;
        const bool flags = i.live != 0;
        Reach(stubs.guard[align][Stubs::Slot(addr)][flags],
              {.pc = i.pc | u32(thumb), .info = Access::Pack(cost, rd, kind), .addr = u8(addr), .load = load, .flags = flags,
               .unsure = unsure, .assumed = !unsure && !(Aligned(rn) && immediate), .far = Stack(rn)});
        // What the block may rely on from here
        const bool shown = load && kind == Access::Word && evenAccess;
        if (wb || shown)
            known[rn].even = op >> 28 == 14 && (even || shown) && (!wb || evenOffset);
        if (load && rd != 15) {
            Forget(rd);
            if (kind == Access::Double)
                Forget(rd + 1);
        }
        cost = before + price;
        if (rd == 15 && load) {
            Interwork();
            const u32 jump = env.JumpCost(i.pc);
            cost += jump;
            LeaveIndirect();
            cost -= jump;
            Join(skip);
            return skip != ~0u;
        }
        Join(skip);
        return true;
    }
    // Do a transfer, for a store behind a call of its guard.
    void Reach(u32 guard, Site s) {
        s.fast = s.load && env.Windowed(s.pc);
        s.far = s.far && s.fast && env.Far();
        if (s.load && !s.fast)
            a.Move(0, s.addr); // where the stub expects it
        s.at = origin + a.used;
        if (!s.fast)
            a.BL(Stub(s.load ? stubs.late : guard));
        EmitAccess(a, s);
        s.words = origin + a.used - s.at - 1;
        sites[siteCount++] = s;
    }
    // Access to a device register whose address is known
    bool Device(const Instr &i, const Port &port, bool sure, u32 where, u32 offset, bool load, u32 kind) {
        const unsigned rn = (i.op >> 16) & 15, rd = (i.op >> 12) & 15;
        if (port.kind == Port::None || (!sure && port.kind != Port::Push))
            return false;
        const bool flags = i.live != 0;
        const u32 skip = Skip(i);
        switch (port.kind) {
        case Port::Load: {
            const unsigned h = Dest(rd, 0);
            Constant(h, port.host);
            a.Put((port.half || kind == Access::Half ? 0xe1d000b0 : 0xe5900000) | h << 16 | h << 12);
            Commit(rd, h);
            Forget(rd);
            break;
        }
        case Port::Store: {
            const unsigned v = Use(i, rd, 1);
            Constant(14, port.host);
            a.Put((port.half ? 0xe1ce00b0 : 0xe58e0000) | v << 12);
            Raise(port);
            break;
        }
        case Port::Interrupt:
            if (flags) {
                a.SaveFlags(14);
                a.Store(14, Flags);
            }
            a.Move(1, Use(i, rd, 1));
            Constant(0, where);
            a.BL(Stub(stubs.interrupt));
            a.Put(i.pc | u32(thumb));
            a.Put(Access::Pack(cost, rd, kind));
            if (flags) {
                a.Load(1, Flags);
                a.RestoreFlags(1);
            }
            break;
        case Port::Push: {
            u32 other = ~0u;
            if (!sure) {
                const unsigned base = Use(i, rn, 0);
                Add(0, base, offset);
                if (flags)
                    a.SaveFlags(1);
                a.Put(0xe220e301);      // eor lr,r0,#0x04000000
                a.Put(0xe24eeb01);      // sub lr,lr,#0x400
                a.Put(0xe35e0040);      // cmp lr,#0x40
                other = a.B(0, 2);
                if (flags)
                    a.RestoreFlags(1);
                Fix &f = Slow(Fix::SlowStore, other, i, flags);
                f.rd = rd;
                f.access = kind;
                f.addr = 0;
            }
            const u32 index = fixCount;
            const unsigned v = Use(i, rd, 1);
            a.Load(14, Ctx);
            a.Put(0xe59e0000 | CGx);
            a.Put(0xe4800004 | v << 12); // str v,[r0],#4
            a.Put(0xe58e0000 | CGx);
            if (flags)
                a.SaveFlags(1);
            a.Put(0xe3100fff);           // tst r0,#PushBytes-4
            Fix &f = Slow(Fix::SlowStore, a.B(0, 0), i, flags);
            f.access = Access::Drain;
            f.addr = 0;
            if (flags)
                a.RestoreFlags(1);
            f.back = a.used;
            if (other != ~0u)
                fixes[index - 1].back = a.used;
            break;
        }
        default: {
            if (flags)
                a.SaveFlags(1);
            Constant(0, where);
            Fix &f = Slow(load ? Fix::SlowLoad : Fix::SlowStore, a.B(0), i, flags);
            f.target = v5 ? where : 0;
            f.rd = rd;
            f.access = kind;
            f.addr = 0;
            f.back = a.used;
            if (load) {
                Forget(rd);
                if (kind == Access::Double)
                    Forget(rd + 1);
            }
        }
        }
        Join(skip);
        return true;
    }
    // Mark the operands behind lr as changed.
    void Raise(const Port &port) {
        if (!port.flag)
            return;
        a.Put(0xe3a00001);              // mov r0,#1
        const s32 d = port.flag - port.host;
        a.Put((d < 0 ? 0xe54e0000 : 0xe5ce0000) | u32(d < 0 ? -d : d)); // strb r0,[lr,#..]
    }
    // r0 was loaded from memory and becomes the program counter.
    void Interwork() {
        if (!v5)
            a.Put(thumb ? 0xe3800001 : 0xe3c00003);
    }
    void Add(unsigned rd, unsigned rn, u32 v) {
        u32 enc;
        const u32 neg = 0u - v;
        if (Assembler::Immediate(v, enc))
            a.Put(0xe2800000 | rn << 16 | rd << 12 | enc);
        else if (Assembler::Immediate(neg, enc))
            a.Put(0xe2400000 | rn << 16 | rd << 12 | enc);
        else {
            // A load or store offset has twelve bits, two parts do.
            const bool minus = s32(v) < 0;
            const u32 m = minus ? neg : v;
            const u32 op = minus ? 0xe2400000 : 0xe2800000;
            a.Put(op | rn << 16 | rd << 12 | 0xc00 | m >> 8);
            a.Put(op | rd << 16 | rd << 12 | (m & 255));
        }
    }
    void Exclusive(const Instr &i, u32 code) {
        const u32 op = i.op;
        const unsigned rn = (op >> 16) & 15, rd = (op >> 12) & 15, rm = op & 15;
        const bool byte = op & (1 << 22), flags = i.live != 0;
        const u32 kind = byte ? Access::SwapByte : Access::Swap;
        const u32 single = byte ? Access::Byte : Access::Word, before = cost;
        cost += code;
        const u32 price = env.DataCost(code, single, 1, true, known[rn].valid, known[rn].value) +
                          env.DataCost(0, single, 1, false, known[rn].valid, known[rn].value);
        const u32 skip = Skip(i);
        const unsigned addr = Use(i, rn, 0);
        const u32 site = Guard(addr, byte ? 0 : 3, flags);
        Fix &f = Slow(Fix::SlowLoad, site, i, flags);
        f.rd = rd;
        f.access = kind;
        f.addr = addr;
        f.list = rm;
        a.Put(0xe08e0000 | addr);       // add r0,lr,addr
        const unsigned value = Use(i, rm, 1), h = Dest(rd, 14);
        a.Put((byte ? 0xe1400090 : 0xe1000090) | h << 12 | value);
        Commit(rd, h);
        Forget(rd);
        f.back = a.used;
        cost = before + price;
        Join(skip);
    }
    bool Fallback(const Instr &i) {
        if (cost)
            Charge(cost, false);
        Constant(0, i.pc | u32(thumb));
        a.Put(0xe3a01000 | Interpret);
        a.B(Stub(stubs.exit));
        return false;
    }

    bool Multiple(const Instr &i, u32 code) {
        const u32 op = i.op, regs = op & 0xffff;
        const unsigned rn = (op >> 16) & 15;
        const bool pre = op & (1 << 24), up = op & (1 << 23), wb = op & (1 << 21), load = op & (1 << 20);
        u32 n = 0;
        for (u32 m = regs; m; m &= m - 1)
            ++n;
        // Base in the list has several corner cases. Loads without
        // writeback are the only common one.
        if ((regs >> rn & 1) && wb)
            return Fallback(i);
        if (!load && (regs & 0x8000))
            return Fallback(i);
        const u32 before = cost;
        cost += code;
        const bool sure = known[rn].valid;
        const u32 price = env.DataCost(code, Access::Word, n, load, sure, known[rn].value);
        const u32 skip = Skip(i);
        const int pinned = HostOf(rn);
        const unsigned base = Use(i, rn, 0);
        const u32 low = up ? (pre ? 4 : 0) : (pre ? -4 * n : 4 - 4 * n);
        unsigned addr = base;
        Port port;
        if (known[rn].sure)
            port = env.Find(known[rn].value + low, Access::Word, n, load);
        const bool direct = port.kind == Port::Load || port.kind == Port::Store;
        if (low && !direct) {
            Add(0, base, low);
            addr = 0;
        }
        const bool flags = i.live != 0;
        const Site site{.pc = i.pc | u32(thumb), .info = cost, .list = regs, .addr = 0, .load = load, .multi = true, .flags = flags, .unsure = rn != 13, .far = Stack(rn)};
        if (direct) {
            if (!load) {
                Constant(14, port.host);
                Raise(port);
            }
            Constant(0, port.host);
            EmitAccess(a, site);
        } else {
            a.Move(0, addr);
            Reach(n > 1 ? stubs.any[flags] : stubs.multi[n][flags], site);
        }
        if (wb) {
            const u32 delta = up ? 4 * n : -4 * n;
            if (pinned >= 0) {
                Add(pinned, pinned, delta);
            } else {
                a.Load(1, rn * 4);
                Add(1, 1, delta);
                a.Store(1, rn * 4);
            }
            if (op >> 28 == 14)
                known[rn].value += delta;
            else
                Forget(rn);
        }
        if (load && !direct && op >> 28 == 14)
            known[rn].even = true;
        if (load)
            for (u32 m = regs & 0x7fff; m; m &= m - 1)
                Forget(__builtin_ctz(m));
        cost = before + price;
        if (regs & 0x8000) {
            Interwork();
            const u32 jump = env.JumpCost(i.pc);
            cost += jump;
            LeaveIndirect();
            cost -= jump;
            Join(skip);
            return skip != ~0u;
        }
        Join(skip);
        return true;
    }

    bool Branch(const Instr &i, bool) {
        const u32 cond = i.op >> 28;
        const u32 at = u32(&i - list);
        const u32 jump = env.JumpCost(i.target);
        if (i.link) {
            const u32 skip = cond >= 14 ? ~0u : a.B(0, cond ^ 1);
            Constant(1, thumb ? (i.pc + i.size) | 1 : i.pc + 4);
            a.Store(1, 14 * 4);
            Leave(i.target, 0, false, jump);
            if (skip == ~0u)
                return false;
            a.Fix(skip);
            Leave((i.pc + i.size) | u32(thumb), 15, false);
            return false;
        }
        const bool idle = IdleLoop(i.target, at);
        if (cond >= 14) {
            Leave(i.target, Needs(i.target), idle, jump);
            return false;
        }
        Fix &f = fixes[fixCount++];
        f = {};
        f.kind = Fix::Taken;
        f.site = a.B(0, cond);
        f.cost = cost + jump;
        f.target = i.target;
        f.list = Needs(i.target);
        f.access = idle;
        return true;
    }

    bool Exchange(const Instr &i) {
        const u32 skip = Skip(i);
        const unsigned rm = i.op & 15;
        if (rm == 15)
            Constant(0, thumb ? PC(i) & ~3u : PC(i));
        else
            a.Move(0, Use(i, rm, 0));
        if (i.link) {
            Constant(1, thumb ? (i.pc + 2) | 1 : i.pc + 4);
            a.Store(1, 14 * 4);
        }
        const u32 jump = env.JumpCost(i.pc);
        cost += jump;
        LeaveIndirect();
        cost -= jump;
        Join(skip);
        return skip != ~0u;
    }
};
} // namespace belle::rec
