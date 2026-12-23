// SPDX-License-Identifier: GPL-3.0-or-later
// Native, headless driver for recording reproducible input from power-on.
#include "NDS.h"
#include "../app/cartridge.h"
#include "Args.h"
#include "../app/replay.h"
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
using namespace melonDS;

struct File {
    FILE *fp = nullptr;
    ~File() {
        if (fp) fclose(fp);
    }
    bool Read(u32 offset, void *out, u32 len) {
        return fseek(fp, offset, SEEK_SET) == 0 && fread(out, 1, len, fp) == len;
    }
};
int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        fprintf(stderr, "usage: %s game.nds [test.bin] < inputs.txt\n", argv[0]);
        return 1;
    }
    using Card = belle::Cartridge<File>;
    auto rom = std::make_unique<Card>();
    FILE *file = rom->file.fp = fopen(argv[1], "rb");
    if (!file || fseek(file, 0, SEEK_END)) return 1;
    auto len = ftell(file);
    if (len < 0 || len > 512 * 1024 * 1024) return 1;
    auto cart = Card::Load(std::move(rom), len);
    if (!cart) return 1;
    belle::Recording header;
    header.gameCode = cart->GetHeader().GameCodeAsU32();
    std::vector<belle::Controller> inputs;
    auto ds = std::make_unique<NDS>();
    ds->SetNDSCart(std::move(cart));
    ds->Reset();
    ds->SetupDirectBoot("game.nds");
    ds->RTC.SetDateTime(2026, 12, 20, 12, 0, 0);
    ds->Start();
    const char* audio = std::getenv("MELONDS_PCM_LOG");
    std::unique_ptr<FILE, decltype(&fclose)> sound(audio ? fopen(audio, "wb") : nullptr, fclose);
    if (audio && !sound) return 4;
    char line[1024];
    while (fgets(line, sizeof(line), stdin)) {
        auto start = std::chrono::steady_clock::now();
        for (char *word = strtok(line, " \n"); word; word = strtok(nullptr, " \n")) {
            if (argc == 3 && (*word == '<' || *word == '>')) return 2;
            if (*word == '>') {
                Savestate state;
                if (!ds->DoSavestate(&state) || state.Error) return 2;
                file = fopen(word + 1, "wb");
                if (!file || fwrite(state.Buffer(), 1, state.Length(), file) != state.Length()) return 2;
                fclose(file);
                continue;
            }
            if (*word == '<') {
                file = fopen(word + 1, "rb");
                if (!file) return 2;
                auto mem = std::make_unique<u8[]>(Savestate::DEFAULT_SIZE);
                size_t size = fread(mem.get(), 1, Savestate::DEFAULT_SIZE, file);
                fclose(file);
                Savestate state(mem.get(), size, false);
                if (state.Error || !ds->DoSavestate(&state) || state.Error) return 2;
                continue;
            }
            int frames, x = -1, y = -1;
            unsigned mask = 0;
            if (sscanf(word, "%d,%x,%d,%d", &frames, &mask, &x, &y) < 1) return 3;
            const bool pulse = mask > 0x7fffffff;
            if (pulse) mask = 0u - mask;
            if (frames < 0 || mask > 4095 || x < -1 || x > 255 || y > 191 || (x >= 0 && y < 0)) return 3;
            for (int f = 0; f < frames; ++f) {
                const auto buttons = static_cast<u16>(pulse && f % 12 >= 5 ? 0 : mask);
                if (argc == 3) {
                    if (inputs.size() >= belle::Recording::MaxFrames) return 3;
                    inputs.push_back({buttons, static_cast<u8>(x), static_cast<u8>(y)});
                }
                ds->SetKeyMask(~buttons);
                if (x >= 0) ds->TouchScreen(x, y);
                else ds->ReleaseScreen();
                ds->RunFrame();
                s16 pcm[2048];
                const int samples = ds->SPU.ReadOutput(pcm, 1024);
                if (sound && samples > 0) fwrite(pcm, 4, samples, sound.get());
            }
        }
        void *top, *bottom;
        ds->GPU.GetFramebuffers(&top, &bottom);
        FILE *out = fopen("screens.bgra", "wb");
        if (!out) return 4;
        fwrite(top, 4, 256 * 192, out);
        fwrite(bottom, 4, 256 * 192, out);
        fclose(out);
        header.checksum = belle::ScreenCRC(top, bottom);
        printf("RAM %08x ", CRC32(ds->MainRAM, 4194304));
        printf("frame %u pc %08x %08x crc %08x in %.2fs\n", ds->NumFrames, ds->ARM9.R[15],
               ds->ARM7.R[15], header.checksum,
               std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
        fflush(stdout);
    }
    if (argc == 3) {
        header.count = inputs.size();
        FILE *out = fopen(argv[2], "wb");
        if (!out || !header.count || fwrite(&header, sizeof(header), 1, out) != 1 ||
            fwrite(inputs.data(), sizeof(inputs[0]), inputs.size(), out) != inputs.size() || fclose(out))
            return 4;
    }
}
