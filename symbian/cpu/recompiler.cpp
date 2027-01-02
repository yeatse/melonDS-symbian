// SPDX-License-Identifier: GPL-3.0-or-later
#include "rec_runtime.h"
#include "ARM.h"
#include "ARMInterpreter.h"
#include "NDS.h"
#include "jit_pages.h"
#include "quiet.h"
#include "recompiler.h"
#include "window.h"
#include "../app/watch.h"
#include "../video/guard.h"
#include <cstring>
#include <e32debug.h>
#include <e32std.h>

namespace belle::jit {
CodePages pages{};
u32 generation[2]{};
}
namespace belle::rec {
using namespace melonDS;
using melonDS::s64;
using melonDS::u64;
bool active;
Stats stats[2];

namespace {
constexpr u32 ArenaWords = 1u << 20;
// Places that meet devices get more code while a block runs, when nothing can
// be thrown away. This much is always left for them.
constexpr u32 SpareWords = 1u << 15;
constexpr u32 MaxRecords = 24576, Buckets = 8192;
constexpr u32 PageCount = sizeof(jit::CodePages) / sizeof(jit::CodePage);

struct Record {
    u32 key;          // pc | T
    u32 code;         // word offset in the arena
    u32 granules;
    u16 page;
    u32 nextInPage, nextInBucket; // index + 1
    u8 cpu, dead;
    u32 sites, siteEnd; // indices in "site", counted down from the end of the arena
};
struct HashEntry {
    u32 key;
    const u32 *code;
};
struct Core {
    Context context;
    ARM *cpu;
    u8 *window;       // host address of guest address 0
    bool windowed;    // the window shows what the CPU sees
    u32 &Read(u32 page) { return reinterpret_cast<u32 *>(window)[window::ReadEntry(page)]; }
    u32 &Write(u32 page) { return reinterpret_cast<u32 *>(window)[window::WriteEntry(page)]; }
    HashEntry *hash;
    u32 generation;
    const u8 *map;    // ARM9 permissions the tables were filled from
    u32 filled[4096]; // guest page of each entry
    u16 owner[4096];  // physical page behind it
    u32 count;
    s64 goal;         // original end of a slice that was cut for an IRQ
    bool cut;
};
Core cores[2];
// Commands on their way to the geometry engine. Nothing can tell that they
// arrive late as long as they do before the next device access or event.
alignas(PushBytes) u32 commands[PushBytes / 4];
RChunk arenaChunk, tableChunk;
u32 *arena;
Stubs stubs;
u32 cursor, records, epoch;
Site *siteLimit;  // the end of the arena. Descriptions grow towards the code.
u32 siteCount;
Record *record;
u32 *bucket;
u32 pageList[PageCount];
#ifdef MELONDS_REC_HOT
// Most frequent causes of slow accesses and interpreted instructions.
struct Hot {
    u32 a, b, count;
} hot[3][512];
void Count(u32 list, u32 a, u32 b) {
    Hot *h = &hot[list][((a * 0x9e3779b1u) ^ (b * 0x85ebca6bu)) >> 23];
    if (h->a == a && h->b == b)
        ++h->count;
    else if (h->count)
        --h->count;
    else
        *h = {a, b, 1};
}
void Report(u32 frame) {
    for (u32 l = 0; l < 3; ++l)
        for (u32 n = 0; n < 10; ++n) {
            Hot *top = hot[l];
            for (Hot &h : hot[l])
                if (h.count > top->count)
                    top = &h;
            if (top->count < 500)
                break;
            RDebug::Printf("melonDS hot%c f=%u %08x %08x %u", "ILS"[l], frame, top->a, top->b, top->count);
            top->count = 0;
        }
    memset(hot, 0, sizeof(hot));
}
#else
inline void Count(u32, u32, u32) {}
inline void Report(u32) {}
#endif

void Publish(u32 first, u32 words) { User::IMB_Range(arena + first, arena + first + words); }

template <class CPU> constexpr u32 Index = std::is_same_v<CPU, ARMv5> ? 0 : 1;
inline u64 &Now(ARMv5 &c) { return c.NDS.ARM9Timestamp; }
inline u64 &Now(ARMv4 &c) { return c.NDS.ARM7Timestamp; }
inline u64 &Target(ARMv5 &c) { return c.NDS.ARM9Target; }
inline u64 &Target(ARMv4 &c) { return c.NDS.ARM7Target; }

// Plain memory behind a guest page, or null for anything with side effects.
u8 *Backing(ARMv5 &cpu, u32 page, bool write) {
    const u32 addr = page << 12;
    auto &nds = cpu.NDS;
    if (!(cpu.PU_Map[page] & (write ? 2 : 1)))
        return nullptr;
    if (addr < cpu.ITCMSize)
        return cpu.ITCM + (addr & (ITCMPhysicalSize - 1));
    if ((addr & cpu.DTCMMask) == cpu.DTCMBase)
        return cpu.DTCM + (addr & (DTCMPhysicalSize - 1));
    if (addr >> 24 == 2)
        return nds.MainRAM + (addr & nds.MainRAMMask);
    if (addr >> 24 == 3 && nds.SWRAM_ARM9.Mem)
        return nds.SWRAM_ARM9.Mem + (addr & nds.SWRAM_ARM9.Mask);
    if (page == 0xffff0 && !write)
        return const_cast<u8 *>(nds.GetARM9BIOS().data());
    return nullptr;
}
u8 *Backing(ARMv4 &cpu, u32 page, bool write) {
    const u32 addr = page << 12;
    auto &nds = cpu.NDS;
    if (addr >> 24 == 2)
        return nds.MainRAM + (addr & nds.MainRAMMask);
    if (addr >> 24 == 3) {
        if (addr < 0x03800000 && nds.SWRAM_ARM7.Mem)
            return nds.SWRAM_ARM7.Mem + (addr & nds.SWRAM_ARM7.Mask);
        return nds.ARM7WRAM + (addr & (nds.ARM7WRAMSize - 1));
    }
    // Only its own code reads the BIOS.
    if (page < 4 && !write)
        return const_cast<u8 *>(nds.GetARM7BIOS().data()) + addr;
    return nullptr;
}
// Page the instruction fetch sees. Differs from data for the TCMs and
// the ARM7 BIOS.
const u8 *CodeBacking(ARMv5 &cpu, u32 page) {
    const u32 addr = page << 12;
    auto &nds = cpu.NDS;
    if (!(cpu.PU_Map[page] & 4))
        return nullptr;
    if (addr < cpu.ITCMSize)
        return cpu.ITCM + (addr & (ITCMPhysicalSize - 1));
    if (addr >> 24 == 2)
        return nds.MainRAM + (addr & nds.MainRAMMask);
    if (addr >> 24 == 3 && nds.SWRAM_ARM9.Mem)
        return nds.SWRAM_ARM9.Mem + (addr & nds.SWRAM_ARM9.Mask);
    if (page == 0xffff0)
        return nds.GetARM9BIOS().data();
    return nullptr;
}
const u8 *CodeBacking(ARMv4 &cpu, u32 page) {
    if (page < 4)
        return cpu.NDS.GetARM7BIOS().data() + (page << 12);
    return Backing(cpu, page, false);
}

// Whether everything a window shows is what the CPU finds there.
bool Windowed(ARMv5 &cpu) {
    if (cpu.ITCMSize > window::RAMStart)
        return false;
    const u32 base = cpu.DTCMBase, size = ~cpu.DTCMMask + 1; // 0 if it is off
    return !size || window::Hole() || base >= window::RAMStart + window::RAMBytes || base + size <= window::RAMStart;
}
bool Windowed(ARMv4 &cpu) { return cpu.NDS.SWRAM_ARM7.Mask == SharedWRAMSize - 1; }

inline jit::CodePage *Page(u32 index) { return reinterpret_cast<jit::CodePage *>(&jit::pages) + index; }

void Forget(Core &core) {
    for (u32 i = 0; i < core.count; ++i) {
        const u32 page = core.filled[i];
        core.Read(page) = 0;
        core.Write(page) = 0;
    }
    core.count = 0;
}

template <class CPU> void Fill(CPU &cpu, u32 addr) {
    Core &core = cores[Index<CPU>];
    const u32 page = addr >> 12;
    u32 &read = core.Read(page), &write = core.Write(page);
    if (read | write)
        return;
    u8 *r = Backing(cpu, page, false), *w = Backing(cpu, page, true);
    if (!r && !w)
        return;
    u32 owner = 0xffff;
    if (auto *p = jit::pages.Locate(cpu.NDS, r ? r : w)) {
        owner = p - Page(0);
        if (p->code | p->watched)
            w = nullptr;
    }
    if (core.count == 4096)
        Forget(core);
    if (r)
        read = u32(r) - (page << 12);
    if (w)
        write = u32(w) - (page << 12);
    core.filled[core.count] = page;
    core.owner[core.count++] = owner;
    ++stats[Index<CPU>].fills;
}

inline u32 BucketOf(u32 key, u32 cpu) { return ((key >> 1) ^ (key >> 13) ^ (cpu * 0x155)) & (Buckets - 1); }

void Reset() {
    cursor = stubs.end;
    siteCount = 0;
    records = 0;
    ++epoch;
    memset(bucket, 0, Buckets * 4);
    memset(pageList, 0, sizeof(pageList));
    for (u32 i = 0; i < PageCount; ++i)
        Page(i)->code = 0;
    for (u32 i = 0; i < 2; ++i)
        memset(cores[i].hash, 0xff, sizeof(HashEntry) << HashBits);
}
// The mapping or the timing of one CPU changed.
void Remap(u32 cpu) {
    Core &core = cores[cpu];
    core.generation = jit::generation[cpu];
    core.windowed = cpu ? Windowed(static_cast<ARMv4 &>(*core.cpu)) : Windowed(static_cast<ARMv5 &>(*core.cpu));
    Forget(core);
    memset(core.hash, 0xff, sizeof(HashEntry) << HashBits);
    for (u32 i = 0; i < Buckets; ++i) {
        u32 *link = &bucket[i];
        while (*link) {
            Record &r = record[*link - 1];
            if (r.cpu == cpu) {
                r.dead = 2;
                *link = r.nextInBucket;
            } else {
                link = &r.nextInBucket;
            }
        }
    }
    ++stats[cpu].flushed;
}

Record *Find(u32 key, u32 cpu, bool dead) {
    for (u32 i = bucket[BucketOf(key, cpu)]; i; i = record[i - 1].nextInBucket) {
        Record &r = record[i - 1];
        if (r.key == key && r.cpu == cpu && !!r.dead == dead)
            return &r;
    }
    return nullptr;
}

constexpr u32 ServiceCost = 60; // what the way through the BIOS takes
template <class CPU> struct Env {
    CPU &cpu;
    u32 page = ~0u;
    const u8 *memory = nullptr;
    const u8 *Look(u32 addr) {
        if (addr >> 12 != page) {
            page = addr >> 12;
            memory = CodeBacking(cpu, page);
        }
        return memory ? memory + (addr & 4095) : nullptr;
    }
    // Whether loads of the block may go to the window. The BIOS of the ARM9
    // lies outside of it, and only its own code reads there.
    bool Windowed(u32 pc) const { return cores[Index<CPU>].windowed && pc < 0xffff0000; }
    // Whether the DTCM, and with it the stack, is shown further on.
    bool Far() const { return Index<CPU> == 0 && window::Hole(); }
    bool Fetch(u32 addr, bool thumb, u32 &op) {
        const u8 *p = Look(addr);
        if (!p)
            return false;
        op = thumb ? *reinterpret_cast<const u16 *>(p) : *reinterpret_cast<const u32 *>(p);
        return true;
    }
    u32 home;
    bool Constant(u32 addr, u32 &value) {
        // Only the page of the block is watched for writes.
        if (addr >> 12 != home || (addr & 3))
            return false;
        if constexpr (std::is_same_v<CPU, ARMv5>) {
            // Data accesses see the DTCM on top of the code.
            if (addr >= cpu.ITCMSize && (addr & cpu.DTCMMask) == cpu.DTCMBase)
                return false;
        }
        return Fetch(addr, false, value);
    }
    Port Find(u32 addr, u32 kind, u32 n, bool load) {
        Port port;
        if (addr >> 24 != 4)
            return port;
        auto &nds = cpu.NDS;
        constexpr bool v5 = std::is_same_v<CPU, ARMv5>;
        if constexpr (v5)
            if ((cpu.PU_Map[addr >> 12] & 3) != 3)
                return port;
        port.kind = Port::Slow;
        const bool word = kind == Access::Word, half = kind == Access::Half;
        if ((!word && !half) || (addr & (word ? 3 : 1)))
            return port;
        const auto plain = [&](void *p, const void *flag = nullptr) {
            port.kind = load ? Port::Load : Port::Store;
            port.host = u32(p);
            port.flag = u32(flag);
        };
        constexpr u32 index = Index<CPU>;
        if (n == 1 && (addr == 0x04000208 || (word && (addr == 0x04000210 || addr == 0x04000214)))) {
            if (load)
                plain(addr == 0x04000208 ? &nds.IME[index] : addr == 0x04000210 ? &nds.IE[index] : &nds.IF[index]);
            else
                port.kind = Port::Interrupt;
        }
        // DMA addresses, and the control word for reading
        if (n == 1 && word && addr - 0x040000b0 < 0x30) {
            auto &dma = nds.DMAs[index * 4 + (addr - 0x040000b0) / 12];
            const u32 reg = (addr - 0x040000b0) % 12;
            if (reg == 0)
                plain(&dma.SrcAddr);
            else if (reg == 4)
                plain(&dma.DstAddr);
            else if (load)
                plain(&dma.Cnt);
        }
        if constexpr (v5) {
            const u32 end = addr + 4 * n;
            if (word && addr >= 0x04000290 && end <= 0x040002a0) {
                if (nds.DivDenominator == nds.DivNumerator + 2)
                    plain(nds.DivNumerator + (addr - 0x04000290) / 4, &nds.DivPending);
            } else if (word && addr >= 0x040002b8 && end <= 0x040002c0) {
                plain(nds.SqrtVal + (addr - 0x040002b8) / 4, &nds.SqrtPending);
            } else if (n == 1 && !load && addr == 0x04000280) {
                plain(&nds.DivCnt, &nds.DivPending);
                port.half = true;
            } else if (n == 1 && !load && addr == 0x040002b0) {
                plain(&nds.SqrtCnt, &nds.SqrtPending);
                port.half = true;
            } else if (n == 1 && !load && word && addr - 0x04000400 < 0x40) {
                port.kind = Port::Push;
            }
        }
        return port;
    }
    // Coprocessor registers whose changes retire all translations
    bool System(u32 op, u32 &value) {
        if constexpr (std::is_same_v<CPU, ARMv5>)
            if ((op & 0x0fff0fff) == 0x0e190f11) { // MRC p15,0,rd,c9,c1,0
                value = cpu.DTCMSetting;
                return true;
            }
        return false;
    }
    BiosTable Service(u32 number) {
        BiosTable t;
        if constexpr (!std::is_same_v<CPU, ARMv5>) {
            const u8 *bios = cpu.NDS.GetARM7BIOS().data();
            const auto word = [&](u32 at) { return *reinterpret_cast<const u32 *>(bios + (at & 0x3ffc)); };
            const u32 handler = 16 + (s32(word(8) << 8) >> 6);
            if (cpu.ExceptionBase || word(handler) != 0xe92d5010 || word(handler + 0x28) != 0xe79ff10c)
                return t;
            const u32 entry = word(handler + 0x30 + 4 * number);
            if (number == 0x1b) { // pitch: add r0,r0,r0; ldr r1,[pc,#-x]; ldrh r0,[r1,r0]
                const u32 load = word(entry + 4);
                if (word(entry) != 0xe0800000 || load >> 12 != 0xe51f1 || word(entry + 8) != 0xe19100b0)
                    return t;
                t.base = word(entry + 12 - (load & 0xfff));
                t.size = 768;
                t.half = true;
            } else if (number == 0x1c) { // volume: sub r1,pc,#x; ldrb r0,[r1,r0]
                const u32 base = word(entry), rot = base >> 7 & 30, imm = base & 255;
                if (base >> 12 != 0xe24f1 || word(entry + 4) != 0xe7d10000)
                    return t;
                t.base = entry + 8 - (rot ? imm >> rot | imm << (32 - rot) : imm);
                t.size = 724;
            }
            t.host = u32(bios) + t.base;
            t.cost = ServiceCost;
        }
        return t;
    }
    u32 CodeCost(u32 pc, bool thumb) {
        if constexpr (std::is_same_v<CPU, ARMv5>) {
            const u32 at = pc + (thumb ? 4 : 8);
            if (at & 2)
                return 0;
            if (at < cpu.ITCMSize)
                return 1;
            const u32 c = cpu.MemTimings[at >> 12][0];
            return c != 0xff ? c : at & 31 ? 1 : 3;
        } else {
            return cpu.NDS.ARM7MemTimings[pc >> 15][thumb ? 1 : 3];
        }
    }
    u32 JumpCost(u32 target) {
        const bool thumb = target & 1;
        if constexpr (std::is_same_v<CPU, ARMv5>) {
            if (target < cpu.ITCMSize)
                return 2;
            const u32 c = cpu.MemTimings[target >> 12][0];
            return c != 0xff ? 2 * c : 4;
        } else {
            const auto &t = cpu.NDS.ARM7MemTimings[target >> 15];
            return thumb ? t[0] + t[1] : t[2] + t[3];
        }
    }
    u32 DataCost(u32 code, u32 kind, u32 count, bool load, bool, u32 addr) {
        s32 numC = code, numD;
        const bool word = kind == Access::Word || kind == Access::Double;
        if constexpr (std::is_same_v<CPU, ARMv5>) {
            if (addr < cpu.ITCMSize || (addr & cpu.DTCMMask) == cpu.DTCMBase) {
                numD = count;
            } else {
                const auto &t = cpu.MemTimings[addr >> 12];
                numD = word ? t[2] + (count - 1) * t[3] : t[1];
            }
            return std::max(numC + numD - 6, std::max(numC, numD));
        } else {
            const auto &t = cpu.NDS.ARM7MemTimings[addr >> 15];
            numD = word ? t[2] + (count - 1) * t[3] : t[0];
            const bool main = addr >> 24 == 2, inside = home >> 12 == 2;
            if (main && inside)
                return numC + numD;
            if (main || inside) {
                if (load)
                    ++(main ? numC : numD);
                return std::max(numC + numD - 3, std::max(numC, numD));
            }
            return numC + numD + load;
        }
    }
};

// The block that contains a word of the arena. They lie in the order of their
// records.
Record &Owner(u32 at) {
    u32 low = 0, high = records;
    while (high - low > 1) {
        const u32 middle = (low + high) / 2;
        (record[middle].code <= at ? low : high) = middle;
    }
    return record[low];
}

template <class CPU> Record *Compile(CPU &cpu, u32 key) {
    constexpr u32 index = Index<CPU>;
    const u32 pc = key & ~1u;
    Env<CPU> env{cpu};
    env.home = pc >> 12;
    const u8 *memory = CodeBacking(cpu, pc >> 12);
    auto *page = memory ? jit::pages.Locate(cpu.NDS, memory) : nullptr;
    if (!page)
        return nullptr;
    constexpr u32 room = Block::MaxWords + Block::MaxInstr * sizeof(Site) / 4 + SpareWords;
    if (cursor + siteCount * (sizeof(Site) / 4) + room > ArenaWords || records == MaxRecords) {
        Reset();
        ++stats[index].flushed;
    }
    u32 live[16];
    memcpy(live, cpu.R, sizeof(live));
    Block block{};
    {
        Translator<Env<CPU>> translator(env, arena + cursor, Block::MaxWords, stubs, index == 0);
        if (!translator.Run(pc, key & 1, cursor, live, block))
            return nullptr;
        for (u32 i = 0; i < block.sites; ++i)
            siteLimit[-1 - s32(siteCount + i)] = translator.sites[i];
    }
    Publish(cursor, block.words);
    // Later calls of the retired version go straight to the new one.
    if (Record *old = Find(key, index, true)) {
        Assembler a(arena, ArenaWords);
        a.used = old->code;
        a.B(cursor);
        Publish(old->code, 1);
    }
    Record &r = record[records++];
    r.key = key;
    r.code = cursor;
    r.sites = siteCount;
    r.siteEnd = siteCount += block.sites;
    r.cpu = index;
    r.dead = 0;
    r.page = page - Page(0);
    auto span = [](u32 from, u32 to) { // inclusive byte offsets
        const u32 a = (from & 4095) >> 7, b = (to & 4095) >> 7;
        return (~0u << a) & (~0u >> (31 - b));
    };
    r.granules = span(pc, pc + block.bytes - 1);
    if (block.literalEnd)
        r.granules |= span(block.literals, block.literalEnd - 1);
    r.nextInPage = pageList[r.page];
    pageList[r.page] = records;
    u32 &head = bucket[BucketOf(key, index)];
    r.nextInBucket = head;
    head = records;
    if (!page->code)
        for (Core &core : cores)
            for (u32 i = 0; i < core.count; ++i)
                if (core.owner[i] == r.page) {
                    core.Write(core.filled[i]) = 0;
                }
    page->code |= r.granules;
    cursor += block.words;
    auto &s = stats[index];
    ++s.compiled;
    s.instructions += block.count;
    s.words += block.words;
    return &r;
}

template <class CPU> const u32 *Lookup(CPU &cpu, u32 key) {
    constexpr u32 index = Index<CPU>;
    // Each address has two places. Half of the table would be empty in ARM code
    // otherwise, and addresses that share a place would throw each other out.
    const u32 place = HashPlace(key);
    HashEntry &h = cores[index].hash[place], &other = cores[index].hash[place ^ 1];
    if (h.key == key)
        return h.code;
    if (other.key == key)
        return other.code;
    Record *r = Find(key, index, false);
    if (!r)
        r = Compile(cpu, key);
    if (!r)
        return nullptr;
    if (h.key != ~0u)
        other = h;
    h.key = key;
    h.code = arena + r->code;
    return h.code;
}

// --- Banked registers -----------------------------------------------------

// Saved r13, r14 and SPSR of a mode. While the mode is active its slots hold
// the registers of the user bank instead.
template <class CPU> inline u32 *Bank(CPU &, u32 mode) { return cores[Index<CPU>].context.bank[mode & 15]; }
// Neither mode is FIQ.
template <class CPU> inline void Switch(CPU &cpu, u32 *r, u32 from, u32 to) {
    if (from == to)
        return;
    const u32 sp = r[13], lr = r[14];
    u32 *out = Bank(cpu, from), *in = Bank(cpu, to);
    if (out) {
        r[13] = out[0];
        r[14] = out[1];
        out[0] = sp;
        out[1] = lr;
    }
    if (in) {
        const u32 usp = r[13], ulr = r[14];
        r[13] = in[0];
        r[14] = in[1];
        in[0] = usp;
        in[1] = ulr;
    }
    if constexpr (std::is_same_v<CPU, ARMv5>)
        cpu.PU_Map = to == 16 ? cpu.PU_UserMap : cpu.PU_PrivMap;
}
inline const u8 *Map(ARMv5 &cpu) { return cpu.PU_Map; }
inline const u8 *Map(ARMv4 &) { return nullptr; }
inline bool Writable(ARMv5 &cpu, u32 page) { return cpu.PU_Map[page] & 2; }
inline bool Writable(ARMv4 &, u32) { return true; }
// MRC, all ones if it needs the interpreter
inline u32 SystemRead(ARMv5 &cpu, u32 op) {
    if ((op >> 8 & 15) != 15)
        return ~0u;
    return cpu.CP15Read((op >> 16 & 15) << 8 | (op & 15) << 4 | (op >> 5 & 7));
}
inline u32 SystemRead(ARMv4 &, u32) { return ~0u; }

inline void Drain(ARMv5 &cpu) {
    u32 *&end = cores[0].context.gx;
    if (__builtin_expect(end == commands, 1))
        return;
    const u32 n = end - commands;
    end = commands;
    auto &gx = cpu.NDS.GPU.GPU3D;
    if (gx.GeometryEnabled)
        for (u32 at = 0; at < n;)
            at += gx.Feed(commands + at, n - at);
}
inline void Drain(ARMv4 &) {}
// Commands take no time, so they may wait here until something looks at the
// geometry engine. Every pass through its code displaces the translated code
// from the cache.
inline void Queue(ARMv5 &cpu, const u32 *words, u32 count) {
    u32 *&end = cores[0].context.gx;
    if (u32(end - commands) + count >= PushBytes / 4)
        Drain(cpu);
    if (count >= PushBytes / 4) {
        for (u32 at = 0; at < count;)
            at += cpu.NDS.GPU.GPU3D.Feed(words + at, count - at);
        return;
    }
    for (u32 i = 0; i < count; ++i)
        end[i] = words[i];
    end += count;
}
// Whether an access may depend on the commands before it or act on the
// geometry engine: DISP3DCNT, DMA, video memory and power control, the engine.
constexpr bool Ordered(u32 addr) {
    const u32 at = addr - 0x04000000;
    return !(at < 0x60 || at - 0x64 < 0x4c || at - 0x100 < 0x140 || at - 0x280 < 0x80 || at >= 0x1000);
}

// --- Slow accesses --------------------------------------------------------

template <class CPU> struct Slow {
    static constexpr u32 index = Index<CPU>;
    static CPU &Get(Frame *) { return *static_cast<CPU *>(cores[index].cpu); }

    // Bring the clock to the instruction that performs the access.
    static void Enter(CPU &cpu, const u32 *desc, Frame *f, u32 cost) {
        Now(cpu) = Target(cpu) - f->cycles + cost;
        cpu.R[15] = desc[0] & 1 ? desc[0] + 3 : desc[0] + 8;
    }
    static void Leave(CPU &cpu, Frame *f, u32 cost) {
        Core &core = cores[index];
        bool stop = cpu.Halted;
        if constexpr (index == 0)
            stop |= !!(cpu.NDS.CPUStop & (CPUStop_GXStall | CPUStop_DMA9));
        const bool interrupt = cpu.IRQ && !(f->cpsr & 0x80);
        if (__builtin_expect(stop || interrupt || jit::generation[index] != core.generation, false)) {
            if (!stop && !core.cut && Target(cpu) > Now(cpu)) {
                core.cut = true;
                core.goal = Target(cpu);
            }
            if (stop)
                core.cut = false;
            if (Target(cpu) > Now(cpu))
                Target(cpu) = Now(cpu);
            ++stats[index].cuts;
            if (jit::generation[index] != core.generation)
                Forget(core); // the blocks go when the slice ends
        }
        f->cycles = s32(Target(cpu) - Now(cpu)) + cost;
    }
    // A DMA transfer halts the CPU at the store that starts it. The block may go
    // on behind branches that are not taken, and some games stop the channel
    // there as soon as the transfer is over. "regs" are those of a multiple
    // transfer, which has not changed its base yet.
    static void Suspend(CPU &cpu, const u32 *desc, Frame *f, u32 regs = 0) {
        if constexpr (index == 0) {
            if (__builtin_expect(!(cpu.NDS.CPUStop & CPUStop_DMA9), 1))
                return;
            const bool thumb = desc[0] & 1;
            const u32 pc = desc[0] & ~1u, page = pc >> 12;
            const u8 *code = CodeBacking(cpu, page);
            if (!code)
                return;
            code += pc & 4095;
            u32 op = thumb ? *reinterpret_cast<const u16 *>(code) : *reinterpret_cast<const u32 *>(code);
            if (thumb)
                op = FromThumb(op);
            if (regs && (op & (1 << 21)))
                f->r[op >> 16 & 15] += (op & (1 << 23) ? 4 : -4) * __builtin_popcount(regs);
            f->r[15] = thumb ? (pc + 2) | 1 : pc + 4;
            f->cycles = s32(Target(cpu) - Now(cpu));
            f->link = u32(arena + stubs.suspend) - 8;
        }
    }
    // Returns true when the access faults. The exception is entered here.
    static bool Fault(CPU &cpu, u32 addr, bool load, Frame *f) {
        if constexpr (index == 0) {
            if (cpu.PU_Map[addr >> 12] & (load ? 1 : 2))
                return false;
            memcpy(cpu.R, f->r, 15 * 4);
            u32 flags;
            asm volatile("mrs %0, cpsr" : "=r"(flags)); // flags are dead after an abort
            cpu.CPSR = (f->cpsr & 0x07ffffff) | (flags & 0xf8000000);
            cpu.Cycles = 0;
            cpu.DataAbort();
            f->cycles = s32(Target(cpu) - Now(cpu));
            f->link = f->context->abort - 8;
            return true;
        }
        return false;
    }
    // Calls of the BIOS that idle threads make all the time, see also Env::Service.
    // The free BIOS changes the mode and the bank six times for each.
    static bool Service(CPU &cpu, Frame *f, const u32 *desc) requires(index == 1) {
        const u8 *bios = cpu.NDS.GetARM7BIOS().data();
        const auto word = [&](u32 at) { return *reinterpret_cast<const u32 *>(bios + (at & 0x3ffc)); };
        const u32 handler = 16 + (s32(word(8) << 8) >> 6);
        if (cpu.ExceptionBase || word(handler) != 0xe92d5010 || word(handler + 0x28) != 0xe79ff10c)
            return false;
        const u32 number = desc[0] & 1 ? desc[1] & 255 : desc[1] >> 16 & 255;
        const u32 entry = word(handler + 0x30 + 4 * number), cost = desc[2] & 0xffff;
        switch (number) {
        case 3: // wait
            if (s32(f->r[0]) <= 0 || f->r[0] > 1u << 20 || s32(4 * f->r[0]) >= f->cycles - 200)
                return false;
            f->cycles -= 4 * f->r[0];
            f->r[0] = 0;
            break;
        case 6: // halt
            Enter(cpu, desc, f, cost);
            cpu.NDS.ARM7IOWrite8(0x04000301, 0x80);
            f->r[0] = 0x04000000;
            f->r[2] = 0x80;
            Leave(cpu, f, cost);
            return true;
        default:
            return false;
        }
        f->cycles -= ServiceCost;
        return true;
    }
    // Registers that do not depend on the time and change nothing when read.
    static bool Peek(CPU &cpu, u32 addr, u32 &value) {
        auto &nds = cpu.NDS;
        switch (addr) {
        case 0x04000208: value = nds.IME[index]; return true;
        case 0x04000210: value = nds.IE[index]; return true;
        case 0x04000214: value = nds.IF[index]; return true;
        }
        if constexpr (index == 0) {
            if (addr - 0x04000280 < 0x40) {
                value = nds.ReadMath(addr);
                return true;
            }
            if (addr - 0x04000600 < 0x100) {
                Drain(cpu);
                value = nds.GPU.GPU3D.Read32(addr);
                return true;
            }
        }
        return false;
    }
    // Make the code for a site and turn the call into a branch to it.
    static u32 Replace(Site &s, u32 met = 0) {
        const u32 to = cursor;
        if (to + SlowWords + siteCount * (sizeof(Site) / 4) > ArenaWords)
            User::Panic(_L("melonDS access"), s.at);
        Assembler a(arena, ArenaWords);
        a.used = to;
        EmitSlow(a, stubs, s, met);
        s.fast = false;
        cursor = a.used;
        Publish(to, cursor - to);
        a.used = s.at;
        a.B(to);
        Publish(s.at, 1);
        ++stats[index].patched;
        stats[index].words += cursor - to;
        return to;
    }
    // The guard of an access found no page. Either the tables lack it, or this
    // place needs code that can do more. The access starts over in any case.
    static void Miss(u32 addr, const u32 *from, Frame *f) {
        CPU &cpu = Get(f);
        const u32 at = from - arena - 1;
        const Record &owner = Owner(at);
        Site *s = nullptr;
        for (u32 i = owner.sites; i < owner.siteEnd && !s; ++i)
            if (siteLimit[-1 - s32(i)].at == at)
                s = &siteLimit[-1 - s32(i)];
        if (!s)
            User::Panic(_L("melonDS access"), at);
        if (s->exit) {
            // The branch goes there directly from now on.
            const u32 to = Replace(*s), branch = arena[s->branch];
            if ((branch & 0xffffff) == Assembler::Offset(s->branch, at)) {
                arena[s->branch] = (branch & 0xff000000) | Assembler::Offset(s->branch, to);
                Publish(s->branch, 1);
            }
            return;
        }
        if (s->multi) {
            // The next try counts the words.
            if ((arena[at] & 0xffffff) == Assembler::Offset(at, stubs.any[s->flags])) {
                Assembler a(arena, ArenaWords);
                a.used = at;
                a.BL(stubs.multi[__builtin_popcount(s->list)][s->flags]);
                Publish(at, 1);
                return;
            }
        }
        const u32 kind = s->info >> 16 & 15;
        const u32 bytes = s->multi ? 4 * __builtin_popcount(s->list) : 1;
        const u32 align = s->multi || kind == Access::Word ? 3 : kind == Access::Double ? 7
                          : kind == Access::Half || kind == Access::SHalf ? 1 : 0;
        const u32 page = addr >> 12;
        if (s->load)
            Fill(cpu, addr);
        else if (!(addr & align) && (addr + bytes - 1) >> 12 == page) {
            const u32 &bias = cores[index].Write(page);
            if (bias > 1)
                return;
            Fill(cpu, addr);
            if (bias > 1)
                return;
        }
        Replace(*s, index ? 0 : addr);
    }
    // The same for a load without a guard that has faulted at "at". The
    // registers are those of the block and change to those at its first word.
    static bool Repair(u32 *r, u32 at) {
        const Record &owner = Owner(at);
        for (u32 i = owner.sites; i < owner.siteEnd; ++i) {
            Site &s = siteLimit[-1 - s32(i)];
            if (!s.fast || at < s.at || at > s.at + s.words)
                continue;
            if (s.multi && at > s.at) {
                // Behind "add r0,r2,r0" and the transfers before this one
                r[0] -= r[2] + (s.far ? window::FarBytes : 0);
                for (u32 n = s.at + 1; n < at; ++n) {
                    const u32 op = arena[n];
                    if ((op & 0x0fff0000) == 0x08b00000)
                        r[0] -= 4 * __builtin_popcount(op & 0xffff);
                    else if ((op & 0x0fff0fff) == 0x04900004)
                        r[0] -= 4;
                }
            }
            Replace(s, index ? 0 : r[s.addr]);
            r[15] = u32(arena + s.at);
            // From now on this place also takes addresses that are not
            // aligned, so others can no longer rely on it.
            if (s.unsure)
                for (i = owner.sites; i < owner.siteEnd; ++i)
                    if (Site &t = siteLimit[-1 - s32(i)]; t.fast && t.assumed)
                        Replace(t);
            return true;
        }
        return false;
    }
    static u32 Load(u32 addr, const u32 *desc, Frame *f) {
        CPU &cpu = Get(f);
        const u32 cost = desc[1] & 4095, rd = desc[1] >> 12 & 15, kind = desc[1] >> 16 & 15;
        ++stats[index].loads;
        Count(1, desc[0] | index, addr);
        u32 value = 0;
        const bool io = addr >> 24 == 4;
        if (io && kind == Access::Word && Peek(cpu, addr, value))
            return value;
        if constexpr (index == 1)
            if (kind == Access::Half && (addr & ~2u) == 0x040001c0) {
                auto &spi = cpu.NDS.SPI;
                return addr & 2 ? spi.ReadData() : spi.ReadCnt();
            }
        if (io && Ordered(addr))
            Drain(cpu);
        Enter(cpu, desc, f, cost);
        if (Fault(cpu, addr, true, f))
            return 0;
        if (io && kind == Access::Word && !(addr & 0x00800003)) {
            if constexpr (index == 0)
                value = cpu.NDS.ARM9IORead32(addr);
            else
                value = cpu.NDS.ARM7IORead32(addr);
        } else switch (kind) {
        case Access::Word:
            cpu.DataRead32(addr, &value);
            value = ROR(value, (addr & 3) << 3);
            break;
        case Access::Byte:
            cpu.DataRead8(addr, &value);
            break;
        case Access::Half:
            cpu.DataRead16(addr, &value);
            break;
        case Access::SByte:
            cpu.DataRead8(addr, &value);
            value = s32(s8(value));
            break;
        case Access::SHalf:
            cpu.DataRead16(addr, &value);
            value = s32(s16(value));
            break;
        case Access::Double:
            cpu.DataRead32(addr, &value);
            cpu.DataRead32S(addr + 4, &f->r[rd + 1]);
            break;
        case Access::Swap:
            cpu.DataRead32(addr, &value);
            value = ROR(value, (addr & 3) << 3);
            cpu.DataWrite32(addr, f->r[desc[1] >> 20]);
            break;
        case Access::SwapByte:
            cpu.DataRead8(addr, &value);
            cpu.DataWrite8(addr, f->r[desc[1] >> 20]);
            break;
        }
        // The card is busy and has no word yet. Only its own event can
        // change that, and no slice extends past an event.
        if (addr == 0x040001a4 && (value & 0x80800000) == 0x80000000 && Now(cpu) < Target(cpu))
            Now(cpu) = Target(cpu);
        if (!io)
            Fill(cpu, addr);
        Leave(cpu, f, cost);
        return value;
    }
    // Films are decoded into the banks A to D with one store for each pixel or
    // two, so these take a short way.
    static u32 Store(u32 addr, const u32 *desc, Frame *f) {
        if constexpr (index == 0)
            if (const u32 kind = desc[1] >> 16; addr >> 19 == 0x06800000 >> 19 &&
                ((kind == Access::Word && !(addr & 3)) || (kind == Access::Half && !(addr & 1)))) {
                CPU &cpu = Get(f);
                if (Writable(cpu, addr >> 12) && (addr & cpu.DTCMMask) != cpu.DTCMBase) {
                    const u32 info = desc[1], value = f->r[info >> 12 & 15];
                    const u64 now = (Target(cpu) - f->cycles + (info & 4095)) >> cpu.NDS.ARM9ClockShift;
                    auto &gpu = cpu.NDS.GPU;
                    if (kind == Access::Word ? gpu.template StoreLCDC<u32>(addr, value, now)
                                             : gpu.template StoreLCDC<u16>(addr, value, now))
                        return 0;
                }
            }
        return StoreOther(addr, desc, f);
    }
    [[gnu::noinline]] static u32 StoreOther(u32 addr, const u32 *desc, Frame *f) {
        CPU &cpu = Get(f);
        const u32 cost = desc[1] & 4095, rd = desc[1] >> 12 & 15, kind = desc[1] >> 16;
        ++stats[index].stores;
        Count(2, desc[0] | index, addr);
        const u32 value = f->r[rd];
        const bool io = addr >> 24 == 4;
        if constexpr (index == 0) {
            if (io && kind == Access::Word && addr - 0x04000400 < 0x40) {
                Queue(cpu, &value, 1);
                return 0;
            }
            if (kind == Access::Drain || (io && Ordered(addr))) {
                Drain(cpu);
                if (kind == Access::Drain) {
                    if (__builtin_expect(cpu.NDS.CPUStop & CPUStop_GXStall, 0)) {
                        Enter(cpu, desc, f, cost);
                        Leave(cpu, f, cost);
                    }
                    return 0;
                }
            }
            // Commands for the geometry engine take no time, operands of
            // the math unit are not looked at before the result is read.
            if (io && kind == Access::Word) {
                auto &nds = cpu.NDS;
                if (addr - 0x04000400 < 0x1cc) {
                    nds.GPU.GPU3D.Write32(addr, value);
                    if (__builtin_expect(nds.CPUStop & CPUStop_GXStall, 0)) {
                        Enter(cpu, desc, f, cost);
                        Leave(cpu, f, cost);
                    }
                    return 0;
                }
                if (addr - 0x04000290 < 0x30) {
                    nds.WriteMath(addr, value);
                    return 0;
                }
            }
        }
        // Stores next to translated code
        if (!io && !(addr & (kind == Access::Double ? 7 : kind == Access::Word ? 3 : kind == Access::Half ? 1 : 0))) {
            const u32 page = addr >> 12;
            const u32 bias = cores[index].Read(page);
            if (bias && page < 0xffff0 && Writable(cpu, page)) {
                u8 *host = reinterpret_cast<u8 *>(bias + addr);
                if (auto *p = jit::pages.Locate(cpu.NDS, host))
                    jit::Touch(*p, addr, kind == Access::Double ? 8 : 4);
                switch (kind) {
                case Access::Word: *reinterpret_cast<u32 *>(host) = value; break;
                case Access::Byte: *host = value; break;
                case Access::Half: *reinterpret_cast<u16 *>(host) = value; break;
                case Access::Double:
                    reinterpret_cast<u32 *>(host)[0] = value;
                    reinterpret_cast<u32 *>(host)[1] = f->r[rd + 1];
                    break;
                }
                return 0;
            }
        }
        Enter(cpu, desc, f, cost);
        if (Fault(cpu, addr, false, f))
            return 0;
        if (io && kind == Access::Word && !(addr & 0x00800003)) {
            if constexpr (index == 0)
                cpu.NDS.ARM9IOWrite32(addr, value);
            else
                cpu.NDS.ARM7IOWrite32(addr, value);
        } else switch (kind) {
        case Access::Word:
            cpu.DataWrite32(addr, value);
            break;
        case Access::Byte:
            cpu.DataWrite8(addr, value);
            break;
        case Access::Half:
            cpu.DataWrite16(addr, value);
            break;
        case Access::Double:
            cpu.DataWrite32(addr, value);
            cpu.DataWrite32S(addr + 4, f->r[rd + 1]);
            break;
        }
        if (!io)
            Fill(cpu, addr);
        Leave(cpu, f, cost);
        if (io)
            Suspend(cpu, desc, f);
        return 0;
    }
    // Calculate the result at an offset from the first register of the math unit.
    static void Finish(u32 offset) {
        cores[0].cpu->NDS.ReadMath(0x04000280 + offset);
    }
    static u32 Multi(u32 addr, const u32 *desc, Frame *f) {
        CPU &cpu = Get(f);
        const u32 cost = desc[1] >> 17, regs = desc[1] & 0xffff;
        const bool load = desc[1] & 0x10000;
        ++stats[index].multiple;
        Count(2 - !!(desc[1] & 0x10000), desc[0] | index, addr);
        if (addr == 0x04000210 && load && regs < 0x8000 && __builtin_popcount(regs) == 2) {
            // Every interrupt handler begins with this: IE and IF
            f->r[__builtin_ctz(regs)] = cpu.NDS.IE[index];
            f->r[31 - __builtin_clz(regs)] = cpu.NDS.IF[index];
            return 0;
        }
        if constexpr (index == 0) {
            auto &nds = cpu.NDS;
            if (addr - 0x04000280 < 0x40) {
                for (u32 m = regs & 0x7fff, at = addr; m; m &= m - 1, at += 4) {
                    u32 &reg = f->r[__builtin_ctz(m)];
                    if (load)
                        reg = nds.ReadMath(at);
                    else
                        nds.WriteMath(at, reg);
                }
                return 0;
            }
            if (!load && addr - 0x04000400 < 0x40 && nds.GPU.GPU3D.GeometryEnabled) {
                u32 words[16], n = 0;
                for (u32 m = regs; m; m &= m - 1)
                    words[n++] = f->r[__builtin_ctz(m)];
                Queue(cpu, words, n);
                if (__builtin_expect(nds.CPUStop & CPUStop_GXStall, 0)) {
                    Enter(cpu, desc, f, cost);
                    Leave(cpu, f, cost);
                }
                return 0;
            }
            if (addr >> 24 == 4)
                Drain(cpu);
        }
        Enter(cpu, desc, f, cost);
        if (Fault(cpu, addr, load, f))
            return 0;
        u32 pc = 0, at = addr;
        bool first = true;
        for (u32 m = regs; m; m &= m - 1, at += 4) {
            const u32 r = __builtin_ctz(m);
            if (load) {
                u32 &out = r == 15 ? pc : f->r[r];
                first ? cpu.DataRead32(at, &out) : cpu.DataRead32S(at, &out);
            } else {
                first ? cpu.DataWrite32(at, f->r[r]) : cpu.DataWrite32S(at, f->r[r]);
            }
            first = false;
        }
        if (addr >> 24 != 4) {
            Fill(cpu, addr);
            if ((at - 4) >> 12 != addr >> 12)
                Fill(cpu, at - 4);
        }
        Leave(cpu, f, cost);
        if (!load && addr >> 24 == 4)
            Suspend(cpu, desc, f, regs);
        return pc;
    }

    static u32 LeaveBlock(Frame *f, const u32 *desc, u32 to, u32 outcome) {
        f->r[15] = to;
        f->cycles -= desc[2] & 0xffff;
        return outcome;
    }
    static u32 __attribute__((noinline)) Rare(Frame *f, const u32 *desc) {
        Count(0, desc[0], desc[1]);
        return LeaveBlock(f, desc, desc[0], Exit + Interpret);
    }
    // C++ has to look when an interrupt is pending or the permissions of
    // the new mode are different.
    static bool Stop(CPU &cpu, u32 cpsr) {
        return (cpu.IRQ && !(cpsr & 0x80)) || (index == 0 && Map(cpu) != cores[index].map);
    }
    // Registers of the user bank, regs without PC and never empty
    static bool UserTransfer(CPU &cpu, Frame *f, u32 op, u32 *bank) {
        const u32 regs = op & 0x7fff, n = __builtin_popcount(regs);
        const bool load = op & (1 << 20), pre = op & (1 << 24), up = op & (1 << 23);
        const u32 rn = op >> 16 & 15, after = f->r[rn] + (up ? 4 * n : -4 * n);
        const u32 addr = f->r[op >> 16 & 15] + (up ? (pre ? 4 : 0) : (pre ? -4 * n : 4 - 4 * n));
        const u32 last = addr + 4 * n - 4;
        Core &core = cores[index];
        u32 bias = core.Read(addr >> 12);
        if (!bias) {
            Fill(cpu, addr);
            bias = core.Read(addr >> 12);
        }
        if (last >> 12 != addr >> 12) {
            Fill(cpu, last);
            if (core.Read(last >> 12) != bias)
                return false;
        }
        if ((addr & 3) || !bias)
            return false;
        u32 *host = reinterpret_cast<u32 *>(bias + addr);
        if (!load && !(core.Write(addr >> 12) && core.Write(last >> 12))) {
            // next to translated code, or read only
            if (addr >> 12 == 0xffff0 || last >> 12 != addr >> 12 || !Writable(cpu, addr >> 12))
                return false;
            if (auto *p = jit::pages.Locate(cpu.NDS, reinterpret_cast<u8 *>(host)))
                jit::Touch(*p, addr, 4 * n);
        }
        u32 *sp = bank ? bank : &f->r[13];
        u32 m = regs & 0x1fff;
        if (m == 0x1fff) {
            if (load)
                memcpy(f->r, host, 13 * 4);
            else
                memcpy(host, f->r, 13 * 4);
            host += 13;
        } else {
            for (u32 *r = f->r; m; m >>= 1, ++r)
                if (m & 1) {
                    if (load)
                        *r = *host++;
                    else
                        *host++ = *r;
                }
        }
        for (u32 bit = 0x2000; bit < 0x8000; bit <<= 1, ++sp)
            if (regs & bit) {
                if (load)
                    *sp = *host++;
                else
                    *host++ = *sp;
            }
        // See A_LDM for a base that has been loaded.
        if ((op & (1 << 21)) &&
            (!(regs >> rn & 1) || (index == 0 && (regs == 1u << rn || regs >> rn >> 1))))
            f->r[rn] = after;
        return true;
    }

    // Host address of plain guest memory, and the bytes up to the end of its
    // page in "room". Null if every access has to be looked at.
    static u8 *Plain(CPU &cpu, u32 addr, bool write, u32 &room) {
        room = 4096 - (addr & 4095);
        const u32 page = addr >> 12;
        const u32 &bias = write ? cores[index].Write(page) : cores[index].Read(page);
        if (!bias)
            Fill(cpu, addr);
        return bias && !(addr & 3) ? reinterpret_cast<u8 *>(bias + addr) : nullptr;
    }
    static bool Word(CPU &cpu, u32 addr, u32 &value) {
        u32 room;
        const u8 *p = Plain(cpu, addr, false, room);
        if (p)
            value = *reinterpret_cast<const u32 *>(p);
        return p;
    }
    // OS_WaitIrq puts its thread to sleep until any interrupt has been
    // handled, then looks whether it was the right one. Tells whether this
    // holds for all threads of the queue and none of them would find what
    // it waits for. Waking them changes nothing in that case.
    static bool Pointless(CPU &cpu, u32 pc) {
        u32 at, thread;
        if (!FindQueue(pc, [&](u32 from, u32 &op) { return Word(cpu, from, op); }, at) || !Word(cpu, at, at) ||
            !Word(cpu, at, thread))
            return false;
        for (u32 n = 0; thread; ++n) {
            u32 sp, back, mask, flags, code[3];
            if (n == 8 || !Word(cpu, thread + 0x38, sp))
                return false;
            // Frames of OS_RescheduleThread and OS_SleepThread, both hold
            // r4, r5, r6 and lr
            if (!Word(cpu, sp + 28, back) || !Word(cpu, back, code[0]) || !Word(cpu, back + 4, code[1]) ||
                !Word(cpu, back + 8, code[2]))
                return false;
            // ldr r0,[r6]; tst r4,r0; beq
            if (code[0] != 0xe5960000 || code[1] != 0xe1140000 || code[2] != 0x0afffffa)
                return false;
            if (!Word(cpu, sp + 16, mask) || !Word(cpu, sp + 24, at) || !Word(cpu, at, flags) || (mask & flags))
                return false;
            if (!Word(cpu, thread + 0x80, thread))
                return false;
        }
        return true;
    }
    // Sends the whole list at once. The function itself then finds nothing left
    // to send, which it handles by calling the callback right away.
    static u32 SendList(CPU &cpu, Frame *f, const u32 *desc) {
        if constexpr (index == 0) {
            static u32 entry = 0;
            static ListSender sender;
            auto &gx = cpu.NDS.GPU.GPU3D;
            const u32 pc = desc[0], from = f->r[1], bytes = f->r[2];
            if (f->cycles <= 0 || !bytes || (bytes & 3) || !gx.GeometryEnabled ||
                (cpu.NDS.CPUStop & CPUStop_GXStall))
                return Continue;
            const auto fetch = [&](u32 at, u32 &op) { return Word(cpu, at, op); };
            if (entry != pc) {
                if (!sender.Parse(pc, fetch))
                    return Continue;
                entry = pc;
            }
            u32 busy, room, end;
            if (!Word(cpu, sender.busy, busy) || busy)
                return Continue;
            const u8 *list = Plain(cpu, from, false, room);
            if (!list || (room < bytes && Plain(cpu, from + bytes - 4, false, end) != list + bytes - 4))
                return Continue;
            Drain(cpu);
            const u32 words = bytes / 4, done = gx.FeedList(reinterpret_cast<const u32 *>(list), words);
            f->r[1] += done * 4;
            f->r[2] -= done * 4;
            // What the transfers and their interrupts take
            const u32 unit = cpu.NDS.ARM9MemTimings[0x04000400 >> 14][7] + 1;
            f->cycles -= (done * unit << 1) + ListCost + (sender.fast ? 0 : (bytes - 1) / 0x1d8 * ChunkCost);
            if (__builtin_expect(cpu.NDS.CPUStop & CPUStop_GXStall, 0)) {
                Enter(cpu, desc, f, 0);
                Leave(cpu, f, 0);
            }
            if (f->cycles <= 0)
                return LeaveBlock(f, desc, pc, Dispatch);
        }
        return Continue;
    }
    static constexpr u32 ListCost = 1400, ChunkCost = 500;
    static u32 ReadCard(CPU &cpu, Frame *f, const u32 *desc) {
        const u32 pc = desc[0], cost = desc[1] >> 8;
        if constexpr (index == 0) {
            auto &nds = cpu.NDS;
            const auto fetch = [&](u32 at, u32 &op) { return Word(cpu, at, op); };
            CardLoop loop;
            if (f->cycles <= 0 || (~nds.NDSCartSlot.ReadROMCnt(0) & 0x80800000) ||
                nds.DMAsInMode(0, 5) || !loop.Parse(pc, fetch) || f->r[loop.control] != 0x040001a4 ||
                f->r[loop.data] != 0x04100010)
                return Continue;
            u32 &at = f->r[loop.index], room;
            if (at >= loop.limit || (loop.bytes < 16 && f->r[loop.bytes] != at * 4))
                return Continue;
            u8 *const out = Plain(cpu, f->r[loop.base] + at * 4, true, room);
            if (!out)
                return Continue;
            const u32 words = std::min({loop.limit - at, room / 4, u32(f->cycles) / cost + 1});
            Drain(cpu);
            // The last word may schedule the next block.
            f->cycles -= words * cost;
            Enter(cpu, desc, f, 0);
            const u32 done = nds.NDSCartSlot.ReadROMWords(0, reinterpret_cast<u32 *>(out), words);
            f->cycles += (words - done) * cost;
            Now(cpu) -= (words - done) * cost;
            at += done;
            if (loop.bytes < 16)
                f->r[loop.bytes] += done * 4;
            Leave(cpu, f, 0);
            if (f->cycles <= 0)
                return LeaveBlock(f, desc, pc, Dispatch);
        }
        return Continue;
    }
    // Take the samples of the last few milliseconds at once. The latest one is
    // left to the original code behind this. In return the timer keeps quiet
    // for as long.
    static void Listen(CPU &cpu, u32 pc) {
        if constexpr (index == 1) {
            auto &nds = cpu.NDS;
            constexpr u32 Batch = 16;
            auto &timer = nds.Timers[7];
            const auto fetch = [&](u32 at, u32 &op) { return Word(cpu, at, op); };
            MicSampler sampler;
            u32 s, mode, buffer, at, size, old;
            if (nds.IsTimerMuted() || (timer.Cnt & 0xc4) != 0xc0 || !sampler.Parse(pc, fetch) ||
                !Word(cpu, sampler.state, s) || !Word(cpu, s + 0x24, mode) || !Word(cpu, s + 0x28, buffer) ||
                !Word(cpu, s + 0x2c, at) || !Word(cpu, s + 0x30, size) || !Word(cpu, s + 0x38, old))
                return;
            mode >>= 16;
            const bool wide = mode & 1, sign = mode & 2;
            if (buffer >> 24 != 2 || at >= size || size > 0x400000)
                return;
            const u32 left = wide ? (size - at) / 2 : size - at;
            if (left < 2)
                return;
            const u32 n = std::min(Batch, left) - 1;
            const u32 period = ((0x10000u - timer.Reload) << 10) >> timer.CycleShift;
            u32 low = old & 0xffff, value = old >> 16;
            for (u32 i = 0; i < n; ++i) {
                const u32 raw = u16(nds.Mic.Past((n - i) * period)) ^ (sign ? 0u : 0x8000u);
                if (wide) {
                    value = raw & 0xfff0;
                    nds.ARM7Write16(buffer + at, value);
                    at += 2;
                } else {
                    value = raw >> 8;
                    if (at & 1)
                        nds.ARM7Write16(buffer + at - 1, low | value << 8);
                    else
                        low = value;
                    ++at;
                }
            }
            nds.ARM7Write32(s + 0x2c, at);
            nds.ARM7Write32(s + 0x38, low | value << 16);
            nds.MuteTimer(n);
        }
    }
    // Games send sprites this way, all at once or one at a time.
    static u32 Halves(CPU &cpu, Frame *f, const u32 *desc) {
        const u32 pc = desc[0], cost = desc[1] >> 8;
        const bool copy = Routine(desc[1] & 255) == Routine::Copy16;
        u32 &at = f->r[copy ? 12 : 3];
        const u32 from = f->r[0] + at, to = f->r[1] + at;
        const s32 left = s32(f->r[2]) - s32(at);
        if (f->cycles <= 0 || left <= 0 || ((left | to | (copy ? from : 0)) & 1))
            return Continue;
        u32 bytes = std::min<u32>(u32(left), 2 * (u32(f->cycles) / cost + 1));
        // Host address and the bytes up to the end of the page
        const auto plain = [&](u32 addr, bool write) {
            const u32 page = addr >> 12;
            const u32 &bias = write ? cores[index].Write(page) : cores[index].Read(page);
            if (!bias)
                Fill(cpu, addr);
            bytes = std::min(bytes, 4096 - (addr & 4095));
            return bias ? reinterpret_cast<u8 *>(bias + addr) : nullptr;
        };
        const u8 *in = nullptr;
        if (copy && !(in = plain(from, false)))
            return Continue;
        const auto value = [&](u32 i) { return copy ? *reinterpret_cast<const u16 *>(in + i) : u16(f->r[0]); };
        u8 *out = nullptr;
        if (index == 0 && (to >> 24 == 5 || to >> 24 == 6)) {
            Enter(cpu, desc, f, 0);
            for (u32 i = 0; i < bytes; i += 2)
                cpu.NDS.ARM9Write16(to + i, value(i));
        } else if (index == 0 && to >> 24 == 7) {
            auto &nds = cpu.NDS;
            const u32 place = to & 0x7ff;
            if (!(nds.PowerControl9 & (place & 0x400 ? 1 << 9 : 1 << 1)))
                return Continue;
            bytes = std::min(bytes, 1024 - (place & 1023));
            Enter(cpu, desc, f, 0);
            nds.GPU.Sync();
            nds.GPU.OAMDirty |= 1 << (place >> 10);
            out = nds.GPU.OAM + place;
        } else if (!(out = plain(to, true))) {
            return Continue;
        }
        if (out && copy && bytes >= 32 && u32(out - in) >= bytes) {
            memmove(out, in, bytes);
        } else if (out) {
            for (u32 i = 0; i < bytes; i += 2)
                *reinterpret_cast<u16 *>(out + i) = value(i);
        }
        if (copy)
            f->r[3] = value(bytes - 2);
        at += bytes;
        f->cycles -= bytes / 2 * cost;
        // The original finds the end, or this comes again for the next page.
        return bytes == u32(left) && f->cycles > 0 ? u32(Continue) : LeaveBlock(f, desc, pc, Dispatch);
    }
    static u32 Hooked(CPU &cpu, Frame *f, const u32 *desc) {
        const u32 pc = desc[0], cost = desc[1] >> 8;
        const Routine kind = Routine(desc[1] & 255);
        if (kind == Routine::Wake)
            return Pointless(cpu, pc) ? LeaveBlock(f, desc, pc + WakeSkip, Dispatch) : u32(Continue);
        if (kind == Routine::Card)
            return ReadCard(cpu, f, desc);
        if (kind == Routine::List)
            return SendList(cpu, f, desc);
        if (kind == Routine::Mic) {
            Listen(cpu, pc);
            return Continue;
        }
        if (kind == Routine::Copy16 || kind == Routine::Clear16)
            return Halves(cpu, f, desc);
        u32 &from = f->r[0], &to = f->r[1];
        const u32 end = f->r[12];
        const s32 bytes = end - (kind == Routine::Send ? from : to);
        if (f->cycles <= 0 || bytes <= 0 || (bytes & 3))
            return Continue;
        // The rest of the slice decides how far to go.
        u32 words = std::min<u32>(u32(bytes) / 4, u32(f->cycles) / cost + 1);
        f->cycles -= words * cost;
        u32 last = f->r[2];
        const bool fifo = index == 0 && kind == Routine::Send && to - 0x04000400 < 0x40;
        if constexpr (index == 0) {
            if (kind == Routine::Send && (!fifo || !cpu.NDS.GPU.GPU3D.GeometryEnabled)) {
                f->cycles += words * cost;
                return Continue;
            }
        } else if (kind == Routine::Send) {
            f->cycles += words * cost;
            return Continue;
        }
        while (words) {
            u32 room = ~0u, space;
            const u8 *in = nullptr;
            u8 *out = nullptr;
            if (kind != Routine::Clear && !(in = Plain(cpu, from, false, room)))
                break;
            if (!fifo) {
                if (!(out = Plain(cpu, to, true, space)))
                    break;
                room = std::min(room, space);
            }
            const u32 n = std::min(words, room / 4);
            words -= n;
            if (in)
                last = reinterpret_cast<const u32 *>(in)[n - 1];
            if constexpr (index == 0)
                if (fifo) {
                    Queue(cpu, reinterpret_cast<const u32 *>(in), n);
                    from += n * 4;
                    continue;
                }
            if (kind == Routine::Clear) {
                std::fill_n(reinterpret_cast<u32 *>(out), n, from);
            } else {
                // Overlapping copies repeat the first words.
                if (u32(out - in) < n * 4)
                    for (u32 i = 0; i < n; ++i)
                        reinterpret_cast<u32 *>(out)[i] = reinterpret_cast<const u32 *>(in)[i];
                else
                    memmove(out, in, n * 4);
                from += n * 4;
            }
            to += n * 4;
        }
        f->cycles += words * cost;
        if (kind != Routine::Clear)
            f->r[2] = last;
        if constexpr (index == 0)
            if (fifo && __builtin_expect(cpu.NDS.CPUStop & CPUStop_GXStall, 0)) {
                Enter(cpu, desc, f, 0);
                Leave(cpu, f, 0);
            }
        return f->cycles > 0 ? u32(Continue) : LeaveBlock(f, desc, pc, Dispatch);
    }

    // SPSR, bank switches, exceptions. See Outcome in recompiler.h.
    static u32 Special(Frame *f, const u32 *desc) {
        static const u32 fields[16] = {
            0x00000000, 0x000000ff, 0x0000ff00, 0x0000ffff, 0x00ff0000, 0x00ff00ff, 0x00ffff00, 0x00ffffff,
            0xff000000, 0xff0000ff, 0xff00ff00, 0xff00ffff, 0xffff0000, 0xffff00ff, 0xffffff00, 0xffffffff,
        };
        CPU &cpu = Get(f);
        const u32 pc = desc[0], op = desc[1];
        const u32 mode = f->cpsr & 31;
        ++stats[index].special;
        if (__builtin_expect((mode | 1) == 17, 0))
            return Rare(f, desc);
        u32 *const bank = Bank(cpu, mode);
        const auto status = [&] {
            return (f->cpsr & 0x07ffffdf) | (f->flags & 0xf8000000) | (pc & 1) << 5;
        };
        const auto operand = [&](u32 r) {
            if (op & (1 << 25)) {
                const u32 rot = op >> 7 & 30, imm = op & 255;
                return rot ? imm >> rot | imm << (32 - rot) : imm;
            }
            return f->r[r];
        };
        switch (Action(desc[2] >> 16)) {
        case Action::Hook:
            return Hooked(cpu, f, desc);
        case Action::Call: {
            if constexpr (index == 1)
                if (Service(cpu, f, desc))
                    return LeaveBlock(f, desc, pc + (pc & 1 ? 2 : 4), Dispatch);
            const u32 cpsr = status();
            Switch(cpu, f->r, mode, 19);
            cpu.R_SVC[2] = cpsr;
            f->r[14] = (pc & ~1u) + (pc & 1 ? 2 : 4);
            f->cpsr = (cpsr & ~0xbfu) | 0x93;
            return LeaveBlock(f, desc, cpu.ExceptionBase + 8, Dispatch);
        }
        case Action::LoadUser:
        case Action::StoreUser:
            return UserTransfer(cpu, f, op, bank) ? u32(Continue) : Rare(f, desc);
        case Action::Coprocessor: {
            const u32 value = SystemRead(cpu, op);
            if (value == ~0u)
                return Rare(f, desc);
            f->r[op >> 12 & 15] = value;
            return Continue;
        }
        case Action::ReadSaved:
            f->r[op >> 12 & 15] = bank ? bank[2] : status();
            return Continue;
        case Action::WriteSaved: {
            const u32 mask = fields[op >> 16 & 15];
            if (bank)
                bank[2] = (bank[2] & ~mask) | ((operand(op & 15) | 16) & mask);
            return Continue;
        }
        case Action::WriteMode: {
            const u32 mask = fields[op >> 16 & 15] & ~32u;
            const u32 to = (status() & ~mask) | ((operand(op & 15) | 16) & mask);
            if ((to & 31) == 17)
                return Rare(f, desc);
            Switch(cpu, f->r, mode, to & 31);
            f->cpsr = f->flags = to;
            if (Stop(cpu, to))
                return LeaveBlock(f, desc, pc + (pc & 1 ? 2 : 4), Exit + CheckIRQ);
            return Continue;
        }
        case Action::Return: {
            if (!bank)
                return Rare(f, desc);
            const u32 state = bank[2] | 16;
            if ((state & 31) == 17)
                return Rare(f, desc);
            const auto reg = [&](u32 r) { return r == 15 ? pc + 8 : f->r[r]; };
            u32 to = op & (1 << 25) ? reg(op >> 16 & 15) - operand(0) : reg(op & 15);
            Switch(cpu, f->r, mode, state & 31);
            f->cpsr = f->flags = state;
            to = state & 32 ? to | 1 : to & ~3u;
            return LeaveBlock(f, desc, to, Stop(cpu, state) ? Exit + CheckIRQ : u32(Dispatch));
        }
        }
        return Rare(f, desc);
    }
};

// One instruction with the regular core, for everything rare.
template <class CPU> void Step(CPU &cpu) {
    cpu.FillPipeline();
    Count(0, cpu.R[15], cpu.NextInstr[0]);
    if (cpu.CPSR & 0x20) {
        cpu.R[15] += 2;
        cpu.CurInstr = cpu.NextInstr[0];
        cpu.NextInstr[0] = cpu.NextInstr[1];
        if constexpr (Index<CPU> == 0) {
            if (cpu.R[15] & 2) {
                cpu.NextInstr[1] >>= 16;
                cpu.CodeCycles = 0;
            } else {
                cpu.NextInstr[1] = cpu.CodeRead32(cpu.R[15], false);
            }
            ARMInterpreter::THUMBInstrTable[(cpu.CurInstr >> 6) & 0x3ff](&cpu);
        } else {
            cpu.NextInstr[1] = cpu.CodeRead16(cpu.R[15]);
            ARMInterpreter::THUMBInstrTable[cpu.CurInstr >> 6](&cpu);
        }
        return;
    }
    cpu.R[15] += 4;
    cpu.CurInstr = cpu.NextInstr[0];
    cpu.NextInstr[0] = cpu.NextInstr[1];
    if constexpr (Index<CPU> == 0)
        cpu.NextInstr[1] = cpu.CodeRead32(cpu.R[15], false);
    else
        cpu.NextInstr[1] = cpu.CodeRead32(cpu.R[15]);
    const u32 op = cpu.CurInstr;
    if (cpu.CheckCondition(op >> 28))
        ARMInterpreter::ARMInstrTable[((op >> 4) & 15) | ((op >> 16) & 0xff0)](&cpu);
    else if (Index<CPU> == 0 && (op & 0xfe000000) == 0xfa000000)
        ARMInterpreter::A_BLX_IMM(&cpu);
    else
        cpu.AddCycles_C();
}

// R15 follows the convention of the interpreter between instructions.
// The prefetched words are only read again by Step.
template <class CPU> inline u32 Address(const CPU &cpu) {
    const u32 thumb = (cpu.CPSR >> 5) & 1;
    return (cpu.R[15] - (thumb ? 2 : 4)) | thumb;
}
template <class CPU> inline void SetAddress(CPU &cpu, u32 pc) {
    if (pc & 1) {
        cpu.R[15] = (pc & ~1u) + 2;
        cpu.CPSR |= 32;
    } else {
        cpu.R[15] = (pc & ~3u) + 4;
        cpu.CPSR &= ~32u;
    }
}

template <class CPU> void Interrupt(CPU &cpu) {
    const u32 old = cpu.CPSR, pc = Address(cpu);
    if ((old & 31) == 17) {
        cpu.TriggerIRQ();
        Now(cpu) += cpu.Cycles;
        cpu.Cycles = 0;
        return;
    }
    cpu.CPSR = (old & ~0xffu) | 0xd2;
    Switch(cpu, cpu.R, old & 31, 18);
    cpu.R_IRQ[2] = old;
    cpu.R[14] = (pc & ~1u) + 4;
    SetAddress(cpu, cpu.ExceptionBase + 0x18);
    Now(cpu) += 3;
}

template <class CPU> void Loop(CPU &cpu) {
    constexpr u32 index = Index<CPU>;
    Core &core = cores[index];
    auto &s = stats[index];
    using EnterCode = u32 (*)(Context *, const u32 *, s32);
    const auto enter = reinterpret_cast<EnterCode>(arena + stubs.enter);
    core.cut = false;
    for (;;) {
        if (cpu.Halted) {
            if (cpu.Halted == 1 && Now(cpu) < Target(cpu))
                Now(cpu) = Target(cpu);
            break;
        }
        if (cpu.IRQ && !(cpu.CPSR & 0x80)) {
            ++s.irqs;
            Interrupt(cpu);
        }
        if (Now(cpu) >= Target(cpu)) {
            if (!core.cut)
                break;
            core.cut = false;
            Target(cpu) = core.goal;
            continue;
        }
        if (__builtin_expect(jit::generation[index] != core.generation, false))
            Remap(index);
        if constexpr (index == 0)
            if (__builtin_expect(cpu.PU_Map != core.map, false)) {
                core.map = cpu.PU_Map;
                Forget(core);
            }
        const u32 key = Address(cpu);
        const u32 *code = Lookup(cpu, key);
        if (!code) {
            ++s.interpreted;
            Drain(cpu);
            Step(cpu);
            Now(cpu) += cpu.Cycles;
            cpu.Cycles = 0;
            continue;
        }
    again:
        ++s.entries;
        enter(&core.context, code, s32(std::min<u64>(Target(cpu) - Now(cpu), 0x3fffffff)));
        Now(cpu) = Target(cpu) - core.context.cycles;
        if constexpr (index == 0) {
            // The end of the picture and transfers want everything in place.
            const u32 line = cpu.NDS.GPU.VCount;
            if (core.context.aux != Slice || cpu.Halted || line >= 190 || (cpu.NDS.CPUStop & CPUStop_DMA9))
                Drain(cpu);
            if (__builtin_expect(cpu.NDS.CPUStop & CPUStop_GXStall, 0)) {
                core.cut = false;
                if (Target(cpu) > Now(cpu))
                    Target(cpu) = Now(cpu);
            }
        }
        const u32 reason = core.context.aux;
        if (reason == Aborted)
            continue; // DataAbort left the CPU at the vector
        u32 pc = core.context.pc;
        if (__builtin_expect(reason == Stale, 0)) // the call at the start of the block
            pc = Owner(reinterpret_cast<const u32 *>(pc) - arena - 1).key;
        SetAddress(cpu, pc);
        switch (reason) {
        case Slice:
            ++s.slices;
            break;
        case Idle:
            ++s.idle;
            if (!cpu.Halted && Now(cpu) < Target(cpu))
                Now(cpu) = Target(cpu);
            break;
        case Stale:
        case Reason::Lookup:
            ++s.lookups;
            break;
        case CheckIRQ:
            ++s.control;
            break;
        case Interpret:
            ++s.interpreted;
            Step(cpu);
            Now(cpu) += cpu.Cycles;
            cpu.Cycles = 0;
            break;
        default: {
            // A branch wants to be tied to its destination.
            if (jit::generation[index] != core.generation)
                break;
            const u32 before = epoch;
            code = Lookup(cpu, Address(cpu));
            if (code && epoch == before) {
                u32 *site = reinterpret_cast<u32 *>(reason);
                *site = (*site & 0xff000000) | ((code - site - 2) & 0xffffff);
                Publish(site - arena, 1);
                ++s.linked;
            }
            if (code && !cpu.IRQ && !cpu.Halted && Now(cpu) < Target(cpu))
                goto again;
            break;
        }
        }
    }
}

template <class CPU> void Bind(Context &c) {
    c.load = reinterpret_cast<u32>(&Slow<CPU>::Load);
    c.store = reinterpret_cast<u32>(&Slow<CPU>::Store);
    c.multi = reinterpret_cast<u32>(&Slow<CPU>::Multi);
    c.special = reinterpret_cast<u32>(&Slow<CPU>::Special);
    c.miss = reinterpret_cast<u32>(&Slow<CPU>::Miss);
    c.finish = reinterpret_cast<u32>(&Slow<CPU>::Finish);
}

struct HandlerMemory {
    ARMv5 &cpu;
    const u8 *Page(u32 addr) { return Backing(cpu, addr >> 12, false); }
    bool Skip(u32 &pc) {
        const u8 *page = Page(pc);
        if (!page || (pc & 4095) > 4096 - 24)
            return false;
        const auto fetch = [&](u32 at, u32 &op) {
            op = *reinterpret_cast<const u32 *>(page + (at & 4095));
            return true;
        };
        if (u32 literal; !FindQueue(pc, fetch, literal) || !Slow<ARMv5>::Pointless(cpu, pc))
            return false;
        pc += WakeSkip;
        return true;
    }
};
} // namespace

// The BIOS calls the handler that the last words of the DTCM tell.
static bool Handler(ARMv5 &cpu, HandlerMemory &memory, u32 &pc, u32 &sp) {
    const u8 *dtcm = memory.Page(cpu.DTCMBase + 0x3ffc);
    if (!dtcm || jit::generation[0] != cores[0].generation)
        return false;
    pc = *reinterpret_cast<const u32 *>(dtcm + 0xffc);
    sp = ((cpu.CPSR & 31) == 18 ? cpu.R[13] : cpu.R_IRQ[0]) - 24;
    return true;
}

u32 Unmoved(ARMv5 &cpu, u32 irq) {
    HandlerMemory memory{cpu};
    u32 pc, sp;
    if (!Handler(cpu, memory, pc, sp))
        return 0;
    const u32 count = Quiet<HandlerMemory>(memory).Run(pc, sp, 1u << irq);
    // The entry, the slow ROM of the BIOS and the devices cost extra. With this
    // the opening movie of Pokemon Black keeps its pace for thousands of frames.
    return count ? count * 2 + 40 : 0;
}

u32 *Counting(ARMv5 &cpu, u32 irq, u32 &step) {
    // IntrWait of the FreeBIOS: mcr p15,0,r0,c7,c0,4; bl check; beq. From the
    // second round on the registers stay the same until one of the flags in r1
    // appears at the end of the DTCM.
    constexpr u32 Wait = 0xffff0230;
    static constexpr u32 code[] = {0xee070f90, 0xebffffec, 0x0afffffb};
    auto &nds = cpu.NDS;
    if (cpu.Halted != 1 || Address(cpu) != Wait + 4 || cpu.R[0] || cpu.R[12] != 1 || cpu.R[14] != Wait + 8 ||
        (cpu.CPSR & 0x80) || !(nds.IME[0] & 1) || (nds.IE[0] & nds.IF[0]) ||
        memcmp(nds.GetARM9BIOS().data() + (Wait & 0xfff), code, sizeof(code)))
        return nullptr;
    HandlerMemory memory{cpu};
    u32 pc, sp;
    if (!Handler(cpu, memory, pc, sp))
        return nullptr;
    const u8 *flags = memory.Page(cpu.DTCMBase + 0x3ff8);
    if (!flags || (*reinterpret_cast<const u32 *>(flags + 0xff8) & cpu.R[1]))
        return nullptr;
    Quiet<HandlerMemory> first(memory);
    if (first.Run(pc, sp, 1u << irq) || !first.Changed())
        return nullptr;
    const u32 counter = first.Changed(), bias = cores[0].Write(counter >> 12);
    Quiet<HandlerMemory> second(memory, counter);
    // Nothing else may want to know about stores to the page.
    if (!bias || ((counter ^ (cpu.DTCMBase + 0x3ff8)) & ~3u) == 0 || !second.Run(pc, sp, 1u << irq))
        return nullptr;
    step = second.Step();
    return reinterpret_cast<u32 *>(bias + counter);
}

// Calls f(core, page) for every place where a CPU sees this page of main RAM.
template <class F> void Mirrors(unsigned index, F f) {
    auto &nds = cores[0].cpu->NDS;
    const u32 host = u32(nds.MainRAM) + (index << 12);
    for (Core &core : cores)
        for (u32 page = 0x2000 + index; page < 0x3000; page += (nds.MainRAMMask + 1) >> 12)
            if (core.Read(page) == host - (page << 12))
                f(core, page);
}
// Stores to a watched page of main RAM take the slow way, like those next to code.
void Watch(unsigned index) {
    Page(index)->watched = 1;
    Mirrors(index, [](Core &core, u32 page) { core.Write(page) = 0; });
}
void Unwatch(unsigned index) {
    jit::CodePage &page = *Page(index);
    page.watched = 0;
    ++page.serial;
    if (!page.code)
        Mirrors(index, [](Core &core, u32 page) {
            if (&core == &cores[1] || Writable(static_cast<ARMv5 &>(*core.cpu), page))
                core.Write(page) = core.Read(page);
        });
}

void Overwrite(unsigned index, u32 granules) {
    auto *page = Page(index);
    u32 *link = &pageList[index];
    u32 rest = 0;
    while (*link) {
        Record &r = record[*link - 1];
        if (r.dead != 2 && !(r.granules & granules)) {
            rest |= r.granules;
            link = &r.nextInPage;
            continue;
        }
        *link = r.nextInPage;
        if (r.dead)
            continue;
        r.dead = 1;
        Assembler a(arena, ArenaWords);
        a.used = r.code;
        a.BL(stubs.stale);
        Publish(r.code, 1);
        for (u32 i = 0; i < 2; ++i) {
            HashEntry &h = cores[r.cpu].hash[HashPlace(r.key) ^ i];
            if (h.key == r.key)
                h.key = ~0u;
        }
        ++stats[r.cpu].killed;
    }
    page->code = rest;
}

// A load in translated code met no memory in the window. Its place gets slower
// code, and the thread goes on there with the registers it had.
void Faulted(TExcType type) {
    u32 *stack;
    asm volatile("mov %0, sp" : "=r"(stack) : : "memory");
    // User::HandleException does not pass on the frame of the kernel: type,
    // code, address, status, CPSR and r0-r15. The stack was right behind it.
    for (u32 i = 0; i < 128; ++i) {
        u32 *const r = stack + i + 5, at = (r[15] - u32(arena)) / 4;
        if (stack[i] != u32(type) || r[13] != u32(r + 16))
            continue;
        if (at < cursor)
            for (u32 cpu = 0; cpu < 2; ++cpu)
                if (r[2] == u32(cores[cpu].window) &&
                    (cpu ? Slow<ARMv4>::Repair(r, at) : Slow<ARMv5>::Repair(r, at)))
                    return;
        // The ARM7 or DMA uses memory that the ARM9 sees as DTCM.
        if (window::FillHole(stack[i + 2])) {
            ++jit::generation[0];
            return;
        }
        guard::Log("arena %08x+%x", unsigned(u32(arena)), unsigned(cursor * 4));
        watch::Fault(type, stack[i + 2], reinterpret_cast<const TUint32 *>(r));
        break;
    }
    User::Panic(_L("KERN-EXEC"), 3);
}

bool Start() {
    constexpr u32 arenaBytes = ArenaWords * 4;
    constexpr u32 hashBytes = sizeof(HashEntry) << HashBits;
    constexpr u32 bytes = 2 * hashBytes + MaxRecords * sizeof(Record) + Buckets * 4 + 4096;
    if (arenaChunk.CreateLocalCode(arenaBytes, arenaBytes) != KErrNone)
        return false;
    if (tableChunk.CreateLocal(bytes, bytes) != KErrNone) {
        arenaChunk.Close();
        return false;
    }
    arena = reinterpret_cast<u32 *>(arenaChunk.Base());
    u8 *p = tableChunk.Base();
    memset(p, 0, bytes);
    // The tables are still full after a game that was reset.
    for (u32 i = 0; i < 2; ++i) {
        cores[i].window = window::Base(i);
        cores[i].windowed = false;
        memset(cores[i].window - 2 * window::TableBytes, 0, 2 * window::TableBytes);
    }
    for (Core &core : cores) {
        core.hash = reinterpret_cast<HashEntry *>(p);
        p += hashBytes;
        core.count = 0;
        core.generation = ~0u;
        core.map = nullptr;
    }
    record = reinterpret_cast<Record *>(p);
    p += MaxRecords * sizeof(Record);
    bucket = reinterpret_cast<u32 *>(p);
    Assembler a(arena, ArenaWords);
    stubs = EmitStubs(a);
    siteLimit = reinterpret_cast<Site *>(arena + ArenaWords);
    Publish(0, stubs.end);
    Bind<ARMv5>(cores[0].context);
    Bind<ARMv4>(cores[1].context);
    for (Core &core : cores) {
        core.context.table = reinterpret_cast<u32>(core.window);
        core.context.hash = reinterpret_cast<u32>(core.hash);
        core.context.abort = reinterpret_cast<u32>(arena + stubs.abort);
    }
    cores[0].context.gx = commands;
    Reset();
    memset(stats, 0, sizeof(stats));
    User::SetExceptionHandler(Faulted, KExceptionFault);
    active = true;
#ifdef MELONDS_BENCH_CHECKPOINT
    RDebug::Printf("melonDS code base=%08x size=%u edges=%08x bytes=0", u32(arena), arenaBytes, 0);
#endif
    return true;
}
void Log(u32 frame) {
    for (u32 i = 0; i < 2; ++i) {
        auto &s = stats[i];
        RDebug::Printf("melonDS rec%c f=%u entries=%u slices=%u lookups=%u interpreted=%u idle=%u control=%u "
                       "linked=%u irqs=%u cuts=%u",
                       i ? '7' : '9', frame, s.entries, s.slices, s.lookups, s.interpreted, s.idle, s.control,
                       s.linked, s.irqs, s.cuts);
        RDebug::Printf("melonDS rec%c f=%u compiled=%u ops=%u words=%u killed=%u flushed=%u fills=%u loads=%u "
                       "stores=%u multiple=%u special=%u patched=%u arena=%u",
                       i ? '7' : '9', frame, s.compiled, s.instructions, s.words, s.killed, s.flushed, s.fills,
                       s.loads, s.stores, s.multiple, s.special, s.patched, cursor);
        s = {};
    }
    Report(frame);
}
#ifdef MELONDS_BENCH_CHECKPOINT
void Map() {
    for (u32 i = 0; i < records; ++i)
        RDebug::Printf("melonDS block %u %08x %x", record[i].cpu, record[i].key, record[i].code);
}
#endif
void Stop() {
    if (!active)
        return;
    active = false;
    User::SetExceptionHandler(nullptr, 0);
    // The next game is copied to memory before Start. Its writes must not
    // look up blocks of this one.
    for (u32 i = 0; i < PageCount; ++i) {
        Page(i)->code = 0;
        if (Page(i)->watched)
            ++Page(i)->serial;
        Page(i)->watched = 0;
    }
    tableChunk.Close();
    arenaChunk.Close();
}
void Run(ARMv5 &cpu) {
    cores[0].cpu = &cpu;
    cores[0].context.half = &cpu.NDS.GPU.GPU3D.PortHalf;
    cores[0].context.bank[2] = cpu.R_IRQ;
    cores[0].context.bank[3] = cpu.R_SVC;
    cores[0].context.bank[7] = cpu.R_ABT;
    cores[0].context.bank[11] = cpu.R_UND;
    cores[0].context.regs = cpu.R;
    cores[0].context.cpsr = &cpu.CPSR;
    cores[0].context.irq = &cpu.IRQ;
    {
        const auto &nds = cpu.NDS;
        const u8 *base = reinterpret_cast<const u8 *>(&nds.DivCnt);
        const auto at = [&](const void *p) { return u32(static_cast<const u8 *>(p) - base); };
        // The stubs count on these places, see NDS.h.
        if (at(nds.DivNumerator) != 0x10 || at(nds.DivRemainder) != 0x28 || at(&nds.SqrtCnt) != 0x30 ||
            at(&nds.SqrtRes) != 0x34 || at(nds.SqrtVal) != 0x38 || at(&nds.DivPending) != 0x40 ||
            at(&nds.SqrtPending) != 0x41)
            __builtin_trap();
        cores[0].context.math = const_cast<u8 *>(base);
    }
    cores[0].context.ime = &cpu.NDS.IME[0];
    cores[0].context.ie = &cpu.NDS.IE[0];
    cores[0].context.iflag = &cpu.NDS.IF[0];
    Loop(cpu);
}
void Run(ARMv4 &cpu) {
    cores[1].cpu = &cpu;
    cores[1].context.bank[2] = cpu.R_IRQ;
    cores[1].context.bank[3] = cpu.R_SVC;
    cores[1].context.bank[7] = cpu.R_ABT;
    cores[1].context.bank[11] = cpu.R_UND;
    cores[1].context.regs = cpu.R;
    cores[1].context.cpsr = &cpu.CPSR;
    cores[1].context.irq = &cpu.IRQ;
    cores[1].context.ime = &cpu.NDS.IME[1];
    cores[1].context.ie = &cpu.NDS.IE[1];
    cores[1].context.iflag = &cpu.NDS.IF[1];
    Loop(cpu);
}
} // namespace belle::rec
