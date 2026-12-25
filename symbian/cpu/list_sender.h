#pragma once
// Recognizes MI_SendGXCommandAsync(dma, list, bytes, callback, argument) of the
// DS system library and MI_SendGXCommandAsyncFast with the same arguments. The
// first sends a display list to the geometry engine in several DMA transfers
// with two interrupts for each list, the second in one with one interrupt.
#include <cstdint>

namespace belle::rec {
struct ListSender {
    uint32_t busy; // the function waits until this word is 0
    bool fast;

    template <class Fetch> static uint32_t Match(uint32_t pc, Fetch &&fetch, uint32_t &pool) {
        uint32_t op;
        if (!fetch(pc, op) || (op & 0xffffff00) != 0xe92d4000 || (op & 255) < 0x10) // push {r4..,lr}
            return 0;
        uint32_t at = pc + 4;
        for (bool tested = false;; at += 4) {
            if (at == pc + 24 || !fetch(at, op))
                return 0;
            if (op == 0xe3520000 || (op & 0xffff0fff) == 0xe1b00002) // cmp r2,#0 or movs rx,r2
                tested = true;
            else if (tested && (op & 0xffffff00) == 0x1a000000) // bne
                break;
        }
        const uint32_t body = at + 8 + (op & 255) * 4;
        if (!fetch(body, op) || (op & 0xffff0f00) != 0xe59f0000) // ldr rx,[pc,#x]
            return 0;
        pool = body + 8 + (op & 0xfff);
        if (pool - pc > 0x140)
            return 0;
        uint32_t hash = 0x811c9dc5;
        for (at = pc; at < pool; at += 4) {
            if (!fetch(at, op))
                return 0;
            if (op >> 24 == 0xeb) // the destinations are different in each game
                op = 0xeb000000;
            hash = (hash ^ op) * 0x01000193;
        }
        return hash ? hash : 1;
    }
    template <class Fetch> bool Parse(uint32_t pc, Fetch &&fetch) {
        uint32_t pool, status;
        switch (Match(pc, fetch, pool)) {
        case 0x07b01af3: // Pokemon Black, Spirit Tracks
        case 0x32eb64af: // Pokemon Platinum, Phantom Hourglass
        case 0x6a5f375e: // Super Mario 64 DS
        case 0x8edf39ca: // Mario Kart DS
            fast = false;
            return fetch(pool, busy) && fetch(pool + 4, status) && status == 0x04000600;
        case 0x041ef7cc: // Mario Kart DS, New Super Mario Bros.
        case 0x9ab8e9d3: // Pokemon Platinum, Phantom Hourglass
        case 0xe73a43f7: // Spirit Tracks
        case 0x6399e3bf: // Pokemon Black
            fast = true;
            return fetch(pool, busy) && fetch(pool + 8, status) && status == 0x04000400;
        }
        return false;
    }
};
} // namespace belle::rec
