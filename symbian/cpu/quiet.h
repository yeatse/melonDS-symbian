#pragma once
// Tells whether an interrupt handler of the ARM9 would do anything at all.
//
// Some games leave the HBlank interrupt on all the time and their handler only
// walks an empty list, 263 times per frame. This runs such a handler on paper:
// writes to its stack go to a copy, any other write has to store the value that
// is there already, and devices are out of bounds except for the interrupt
// flags. Whatever it does not know counts as an effect.
//
// The one exception is a word that the handler counts up without a look at it.
// Everything else is as before then, so the next interrupts do the same.
#include <cstdint>
#include <cstring>

namespace belle::rec {
template <class Memory> class Quiet {
    using u8 = uint8_t;
    using u16 = uint16_t;
    using u32 = uint32_t;
    using s32 = int32_t;

public:
    // Memory: const u8 *Page(u32 addr), the plain page behind an address or
    // null, bool Skip(u32 &pc), which may step over known code.
    // counter: address of a word that may be counted up
    explicit Quiet(Memory &memory, u32 counter = 0) : memory(memory), counter(counter) {}
    // The word whose change was the reason that Run failed, or 0
    u32 Changed() const { return changed; }
    // What Run added to the counter
    u32 Step() const { return step; }

    // The handler starts at pc with the stack at sp to serve one interrupt.
    // Returns the number of instructions it takes, or 0 if it has an effect.
    u32 Run(u32 pc, u32 sp, u32 irq) {
        const u8 *page = memory.Page(sp - StackBytes);
        if ((sp & 3) || !page || ((sp - StackBytes) >> 12 != (sp - 1) >> 12))
            return 0;
        memcpy(stack, page + ((sp - StackBytes) & 4095), StackBytes);
        base = sp - StackBytes;
        request = irq;
        r[0] = 0x04000000;
        r[13] = sp;
        r[14] = Home;
        thumb = pc & 1;
        at = pc & ~1u;
        for (u32 n = 0; n < Limit; ++n) {
            if ((at & ~3u) == Home)
                return r[13] == sp && (!counter || (counted && (held < 4 || held == 12 || held == None))) ? n : 0;
            if (!(thumb ? Thumb() : Arm()))
                return 0;
        }
        return 0;
    }

private:
    static constexpr u32 StackBytes = 256, Limit = 400, Home = 0xfffffff0, None = 16;
    Memory &memory;
    alignas(4) u8 stack[StackBytes];
    u32 r[16]{}, base = 0, at = 0, request = 0;
    u32 page = ~0u;
    const u8 *host = nullptr;
    u32 codePage = ~0u;
    const u8 *code = nullptr;
    u32 counter, changed = 0, step = 0;
    u32 held = None; // register with the value of the counter
    bool counted = false;
    bool thumb = false, n = false, z = false, c = false, v = false;

    const u8 *Look(u32 addr) {
        if (addr - base < StackBytes)
            return stack + (addr - base);
        if (addr >> 12 != page) {
            page = addr >> 12;
            host = memory.Page(addr);
        }
        return host ? host + (addr & 4095) : nullptr;
    }
    bool Fetch(u32 addr, u32 size, u32 &op) {
        if (addr >> 12 != codePage) {
            codePage = addr >> 12;
            code = memory.Page(addr);
        }
        if (!code)
            return false;
        op = 0;
        memcpy(&op, code + (addr & 4095), size);
        return true;
    }
    bool Read(u32 addr, u32 size, u32 &value) {
        if (addr & (size - 1))
            return false;
        if (addr >> 24 == 4) {
            if (size != 4)
                return false;
            switch (addr) {
            case 0x04000208: value = 1; return true;
            case 0x04000210:
            case 0x04000214: value = request; return true;
            }
            return false;
        }
        const u8 *p = Look(addr);
        if (!p || (counter && (addr & ~3u) == counter))
            return false;
        value = 0;
        memcpy(&value, p, size);
        return true;
    }
    bool Write(u32 addr, u32 size, u32 value) {
        if (addr & (size - 1))
            return false;
        if (addr == 0x04000214 && size == 4)
            return value == request; // acknowledged
        if (addr - base < StackBytes) {
            memcpy(stack + (addr - base), &value, size);
            return true;
        }
        const u8 *p = Look(addr);
        if (!p || (counter && (addr & ~3u) == counter))
            return false;
        if (!memcmp(p, &value, size))
            return true;
        if (size == 4)
            changed = addr;
        return false;
    }
    enum class Use { No, Counts, Looks };
    // Follows the counter through "ldr, add, str". Any other use of its value
    // may decide what the handler does.
    Use Follow(u32 op) {
        const u32 rn = op >> 16 & 15, rd = op >> 12 & 15, kind = op >> 25 & 7;
        const bool load = op & (1 << 20);
        if ((op & 0x0f600000) == 0x05000000 && rn != 15 && rn != held) { // ldr, str with an offset
            const u32 by = op & 4095;
            if ((op & (1 << 23) ? r[rn] + by : r[rn] - by) == counter) {
                if (load && held == None && !counted && rd != 15) {
                    held = rd;
                    return Use::Counts;
                }
                if (load || rd != held || counted)
                    return Use::Looks;
                counted = true;
                return Use::Counts;
            }
        }
        if (held == None)
            return Use::No;
        if (rn == held && rd == held && !counted &&
            ((op & 0x0ff00000) == 0x02800000 || (op & 0x0ff00000) == 0x02400000)) { // add, sub
            const u32 by = op >> 7 & 30, imm = op & 255, value = by ? imm >> by | imm << (32 - by) : imm;
            step += op & (1 << 23) ? value : 0 - value;
            return Use::Counts;
        }
        bool lost = false; // something else is in the register now
        switch (kind) {
        case 1: // data processing with a constant
            if (rn == held)
                return Use::Looks;
            lost = rd == held && (op >> 23 & 3) != 2;
            break;
        case 2:
            if (rn == held || (rd == held && !load))
                return Use::Looks;
            lost = rd == held;
            break;
        case 4:
            if (rn == held || ((op >> held & 1) && !load))
                return Use::Looks;
            lost = op >> held & 1;
            break;
        case 5: break;
        default:
            if (rn == held || rd == held || (op >> 8 & 15) == held || (op & 15) == held)
                return Use::Looks;
        }
        if (lost)
            held = None;
        return Use::No;
    }
    bool Holds(u32 cond) const {
        bool yes;
        switch (cond >> 1) {
        case 0: yes = z; break;
        case 1: yes = c; break;
        case 2: yes = n; break;
        case 3: yes = v; break;
        case 4: yes = c && !z; break;
        case 5: yes = n == v; break;
        case 6: yes = !z && n == v; break;
        default: return true;
        }
        return yes != (cond & 1);
    }
    void Logic(u32 value) {
        n = value >> 31;
        z = !value;
    }
    u32 Sum(u32 a, u32 b, u32 carry, bool flags) {
        const uint64_t wide = uint64_t(a) + b + carry;
        const u32 out = u32(wide);
        if (flags) {
            Logic(out);
            c = wide >> 32;
            v = (~(a ^ b) & (a ^ out)) >> 31;
        }
        return out;
    }
    void Jump(u32 to, bool exchange) {
        if (exchange)
            thumb = to & 1;
        at = to & (thumb ? ~1u : ~3u);
    }
    // Shift by an immediate as ARM encodes it
    u32 Shift(u32 value, u32 kind, u32 by, bool &carry) const {
        switch (kind) {
        case 0:
            if (by)
                carry = value >> (32 - by) & 1;
            return value << by;
        case 1:
            carry = value >> ((by ? by : 32) - 1) & 1;
            return by ? value >> by : 0;
        case 2:
            carry = value >> ((by ? by : 32) - 1) & 1;
            return u32(s32(value) >> (by ? by : 31));
        }
        const bool old = carry;
        carry = value >> (by ? by - 1 : 0) & 1;
        return by ? value >> by | value << (32 - by) : u32(old) << 31 | value >> 1;
    }
    bool Transfer(u32 op, u32 rn, u32 regs, bool load, bool pre, bool up, bool back) {
        const u32 count = __builtin_popcount(regs);
        const u32 start = r[rn] + (up ? 0 : 0u - 4 * count);
        u32 addr = start + (pre == up ? 4 : 0);
        if (!count || (regs & ~0xffffu) || (back && (regs >> rn & 1)))
            return false;
        const u32 end = up ? r[rn] + 4 * count : start;
        u32 to = 0;
        for (u32 i = 0; i < 16; ++i) {
            if (!(regs >> i & 1))
                continue;
            u32 value;
            if (load) {
                if (!Read(addr, 4, value))
                    return false;
                (i == 15 ? to : r[i]) = value;
            } else if (i == 15 || !Write(addr, 4, r[i])) {
                return false;
            }
            addr += 4;
        }
        if (back)
            r[rn] = end;
        if (load && (regs >> 15))
            Jump(to, true);
        return true;
    }

    bool Arm() {
        u32 op;
        if (held == None && memory.Skip(at))
            return true;
        if (!Fetch(at, 4, op))
            return false;
        const u32 pc = at, cond = op >> 28;
        at += 4;
        const auto reg = [&](u32 i) { return i == 15 ? pc + 8 : r[i]; };
        const u32 rn = op >> 16 & 15, rd = op >> 12 & 15, rm = op & 15;
        if (cond == 15) {
            if (op >> 25 != 0x7d)
                return false;
            r[14] = at; // BLX
            thumb = true;
            at = pc + 8 + u32(s32(op << 8) >> 6) + (op >> 23 & 2);
            return true;
        }
        if (!Holds(cond))
            return true;
        if (counter)
            if (const Use use = Follow(op); use != Use::No)
                return use == Use::Counts;
        if ((op & 0x0fffffd0) == 0x012fff10) { // BX, BLX
            const u32 to = reg(rm);
            if (op & 0x20)
                r[14] = at;
            Jump(to, true);
            return true;
        }
        if ((op & 0x0fff0ff0) == 0x016f0f10) { // CLZ
            const u32 value = reg(rm);
            r[rd] = value ? __builtin_clz(value) : 32;
            return rd != 15;
        }
        switch (op >> 25 & 7) {
        case 0:
            if ((op & 0x90) == 0x90) { // halfwords
                const u32 kind = op >> 5 & 3;
                const bool load = op & (1 << 20);
                if (!kind || (!load && kind != 1) || rd == 15)
                    return false;
                const u32 by = op & (1 << 22) ? (op >> 4 & 0xf0) | rm : reg(rm);
                const u32 moved = op & (1 << 23) ? reg(rn) + by : reg(rn) - by;
                const u32 addr = op & (1 << 24) ? moved : reg(rn);
                u32 value = r[rd];
                if (!(load ? Read(addr, kind == 2 ? 1 : 2, value) : Write(addr, 2, value)))
                    return false;
                if (!(op & (1 << 24)) || (op & (1 << 21)))
                    r[rn] = moved;
                if (load)
                    r[rd] = kind == 1 ? value : kind == 2 ? u32(s32(int8_t(value))) : u32(s32(int16_t(value)));
                return true;
            }
            [[fallthrough]];
        case 1: {
            const u32 kind = op >> 21 & 15;
            const bool flags = op & (1 << 20);
            if (!flags && (kind >> 2) == 2)
                return false; // MSR, MRS and others
            bool carry = c;
            u32 b;
            if (op & (1 << 25)) {
                const u32 by = op >> 7 & 30, imm = op & 255;
                b = by ? imm >> by | imm << (32 - by) : imm;
                if (by)
                    carry = b >> 31;
            } else if (op & 16) {
                const u32 by = r[op >> 8 & 15] & 255;
                if (by > 31 || rm == 15 || rn == 15)
                    return false;
                b = by ? Shift(r[rm], op >> 5 & 3, by, carry) : r[rm];
            } else {
                b = Shift(reg(rm), op >> 5 & 3, op >> 7 & 31, carry);
            }
            const u32 a = reg(rn);
            u32 out;
            switch (kind) {
            case 2: case 10: out = Sum(a, ~b, 1, flags); break;
            case 3: out = Sum(b, ~a, 1, flags); break;
            case 4: case 11: out = Sum(a, b, 0, flags); break;
            case 5: out = Sum(a, b, c, flags); break;
            case 6: out = Sum(a, ~b, c, flags); break;
            case 7: out = Sum(b, ~a, c, flags); break;
            default:
                switch (kind) {
                case 0: case 8: out = a & b; break;
                case 1: case 9: out = a ^ b; break;
                case 12: out = a | b; break;
                case 13: out = b; break;
                case 14: out = a & ~b; break;
                default: out = ~b; break;
                }
                if (flags) {
                    Logic(out);
                    c = carry;
                }
            }
            if ((kind >> 2) == 2)
                return true;
            if (rd == 15) {
                if (flags)
                    return false;
                Jump(out, false);
            } else {
                r[rd] = out;
            }
            return true;
        }
        case 3:
            if (op & 16)
                return false;
            [[fallthrough]];
        case 2: {
            bool carry = c;
            const u32 by = op & (1 << 25) ? Shift(reg(rm), op >> 5 & 3, op >> 7 & 31, carry) : op & 4095;
            const u32 moved = op & (1 << 23) ? reg(rn) + by : reg(rn) - by;
            const bool pre = op & (1 << 24), load = op & (1 << 20);
            const u32 size = op & (1 << 22) ? 1 : 4, addr = pre ? moved : reg(rn);
            if (!pre && (op & (1 << 21)))
                return false;
            u32 value = reg(rd);
            if (!(load ? Read(addr, size, value) : rd != 15 && Write(addr, size, value)))
                return false;
            if (!pre || (op & (1 << 21)))
                r[rn] = moved;
            if (load) {
                if (rd == 15)
                    Jump(value, true);
                else
                    r[rd] = value;
            }
            return true;
        }
        case 4:
            if ((op & (1 << 22)) || rn == 15)
                return false;
            return Transfer(op, rn, op & 0xffff, op & (1 << 20), op & (1 << 24), op & (1 << 23), op & (1 << 21));
        case 5:
            if (op & (1 << 24))
                r[14] = at;
            at = pc + 8 + u32(s32(op << 8) >> 6);
            return true;
        }
        return false;
    }

    bool Thumb() {
        u32 op;
        if (held != None || !Fetch(at, 2, op))
            return false;
        const u32 pc = at;
        at += 2;
        const auto reg = [&](u32 i) { return i == 15 ? pc + 4 : r[i]; };
        const u32 rd = op & 7, rs = op >> 3 & 7, rn = op >> 6 & 7, big = op >> 8 & 7, imm = op & 255;
        const auto access = [&](u32 addr, u32 size, u32 to, bool load) {
            return load ? Read(addr, size, r[to]) : Write(addr, size, r[to]);
        };
        switch (op >> 11) {
        case 0: case 1: case 2:
            r[rd] = Shift(r[rs], op >> 11, op >> 6 & 31, c);
            Logic(r[rd]);
            return true;
        case 3: {
            const u32 b = op & (1 << 10) ? rn : r[rn];
            r[rd] = op & (1 << 9) ? Sum(r[rs], ~b, 1, true) : Sum(r[rs], b, 0, true);
            return true;
        }
        case 4: Logic(r[big] = imm); return true;
        case 5: Sum(r[big], ~imm, 1, true); return true;
        case 6: r[big] = Sum(r[big], imm, 0, true); return true;
        case 7: r[big] = Sum(r[big], ~imm, 1, true); return true;
        case 8: {
            if (op & (1 << 10)) {
                const u32 to = (op & 7) | (op >> 4 & 8), from = op >> 3 & 15;
                const u32 value = reg(from);
                switch (op >> 8 & 3) {
                case 0:
                case 2: {
                    const u32 out = op >> 8 & 3 ? value : reg(to) + value;
                    if (to == 15)
                        Jump(out | 1, true);
                    else
                        r[to] = out;
                    return true;
                }
                case 1: Sum(reg(to), ~value, 1, true); return true;
                }
                if (op & 0x80)
                    r[14] = at | 1;
                Jump(value, true);
                return true;
            }
            u32 &d = r[rd];
            const u32 s = r[rs];
            switch (op >> 6 & 15) {
            case 0: d &= s; break;
            case 1: d ^= s; break;
            case 8: Logic(d & s); return true;
            case 9: d = Sum(~s, 0, 1, true); return true;
            case 10: Sum(d, ~s, 1, true); return true;
            case 11: Sum(d, s, 0, true); return true;
            case 12: d |= s; break;
            case 14: d &= ~s; break;
            case 15: d = ~s; break;
            default: return false;
            }
            Logic(d);
            return true;
        }
        case 9: return Read(((pc + 4) & ~3u) + imm * 4, 4, r[big]);
        case 10: case 11: {
            const u32 addr = r[rs] + r[rn];
            switch (op >> 9 & 7) {
            case 0: return access(addr, 4, rd, false);
            case 1: return access(addr, 2, rd, false);
            case 2: return access(addr, 1, rd, false);
            case 4: return access(addr, 4, rd, true);
            case 5: return access(addr, 2, rd, true);
            case 6: return access(addr, 1, rd, true);
            }
            return false;
        }
        case 12: case 13: return access(r[rs] + (op >> 4 & 124), 4, rd, op & (1 << 11));
        case 14: case 15: return access(r[rs] + (op >> 6 & 31), 1, rd, op & (1 << 11));
        case 16: case 17: return access(r[rs] + (op >> 5 & 62), 2, rd, op & (1 << 11));
        case 18: case 19: return access(r[13] + imm * 4, 4, big, op & (1 << 11));
        case 20: r[big] = ((pc + 4) & ~3u) + imm * 4; return true;
        case 21: r[big] = r[13] + imm * 4; return true;
        case 22: case 23:
            if ((op & 0xff00) == 0xb000) {
                r[13] += op & 128 ? 0u - (op & 127) * 4 : (op & 127) * 4;
                return true;
            }
            if ((op & 0xf600) != 0xb400)
                return false;
            if (op & (1 << 11))
                return Transfer(op, 13, imm | (op & 256) << 7, true, false, true, true);
            return Transfer(op, 13, imm | (op & 256) << 6, false, true, false, true);
        case 26: case 27:
            if ((op >> 8 & 15) >= 14)
                return false;
            if (Holds(op >> 8 & 15))
                at = pc + 4 + u32(s32(int8_t(imm)) * 2);
            return true;
        case 28: at = pc + 4 + u32(s32(op << 21) >> 20); return true;
        case 30: r[14] = pc + 4 + u32(s32(op << 21) >> 9); return true;
        case 29: case 31: {
            const u32 to = r[14] + (op & 2047) * 2;
            r[14] = at | 1;
            Jump(op & (1 << 12) ? to | 1 : to & ~3u, true);
            return true;
        }
        }
        return false;
    }
};
} // namespace belle::rec
