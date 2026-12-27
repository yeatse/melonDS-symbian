// SPDX-License-Identifier: GPL-3.0-or-later
#include "NDS.h"
#include "Args.h"
#include "cartridge.h"
#include "display.h"
#include "audio.h"
#include "watch.h"
#include "../cpu/rec_runtime.h"
#include "replay.h"
#include "profile.h"
#include "frame_clock.h"
#include "../video/raster.h"
#include "../video/compose.h"
#include "library.h"
#include "menu.h"
#include "paths.h"
#include "settings.h"
#include "ui.h"
#include "../video/guard.h"
#include "bench.h"
#include "files.h"
#include <mimalloc.h>
#include "report.h"
#include <e32debug.h>
#include <e32std.h>
#include <f32file.h>
#include <hal.h>
#include <cstdio>
#include <cstring>

namespace melonDS::Platform {
extern bool stopped, saveDirty;
}

namespace belle::profile {
Sample sample{};
#ifdef MELONDS_DIAGNOSTICS
bool enabled, timing;
#endif
Counter linePhase;
Counter Clock() {
    TTime t;
    t.UniversalTime();
    return Counter(t.Int64());
}
} // namespace belle::profile
namespace belle {
namespace {
_LIT(ReplayName, "test.bin");

struct DestroyCore {
    void operator()(NDS *ds) const { ds->~NDS(); }
};

TInt64 now() {
    TTime time;
    time.UniversalTime();
    return time.Int64();
}

class Pacer {
    RTimer timer;
    CounterClock counter{0, 1, true};
    FrameClock clock{0};
    TInt tick = 0, frequency = 0;

    TInt64 Stamp() {
        return frequency ? counter.Sample(User::FastCounter()) : now();
    }

public:
    ~Pacer() { timer.Close(); }

    TInt Open() {
        TInt hz, up;
        if (HAL::Get(HALData::ENanoTickPeriod, tick) != KErrNone || tick <= 0)
            tick = 1000;
        if (HAL::Get(HALData::EFastCounterFrequency, hz) == KErrNone && hz > 0 &&
            HAL::Get(HALData::EFastCounterCountsUp, up) == KErrNone) {
            frequency = hz;
            counter = CounterClock(User::FastCounter(), hz, up);
        }
#ifdef MELONDS_BENCH_CHECKPOINT
        RDebug::Printf("melonDS pacer hz=%d tick=%d", frequency, tick);
#endif
        return timer.CreateLocal();
    }
    void Reset() { clock.Reset(Stamp()); }
    u32 Delay(u32 lines) { return clock.Delay(Stamp(), lines); }
    u32 Request(u32 delay) const { return FrameClock::Request(delay, tick); }
    TInt Wait(u32 request) {
        TRequestStatus result;
        timer.HighRes(result, TInt(request));
        User::WaitForRequest(result);
        return result.Int();
    }
};

TInt loadReplay(RFs &fs, u32 gameCode, Recording &header, Storage &memory) {
    File file;
    TInt size;
    TInt err = file.Open(fs, paths::Private(ReplayName), size);
    if (err == KErrNotFound || err == KErrPathNotFound)
        return KErrNone;
    if (err)
        return err;
    if (!file.Read(0, &header, sizeof(header)) || header.magic != Recording::Magic ||
        header.gameCode != gameCode || !header.count || header.count > Recording::MaxFrames ||
        size != sizeof(header) + sizeof(Controller) * header.count)
        return KErrCorrupt;
    const auto length = size - sizeof(header);
    if ((err = memory.CreateLocal(length, length)))
        return err;
    if (!file.Read(sizeof(header), memory.Base(), length))
        return KErrEof;
    RDebug::Printf("melonDS input trace frames=%u expected=%08x", header.count, header.checksum);
    return KErrNone;
}

TInt loadSave(RFs &fs, const TDesC &name, NDS &ds) {
    File file;
    TInt size;
    TInt err = file.Open(fs, name, size);
    if (err == KErrNotFound || err == KErrPathNotFound)
        return KErrNone;
    if (err)
        return err;
    if (size != ds.GetNDSSaveLength())
        return KErrCorrupt;
    return file.Read(0, ds.GetNDSSave(), size) ? KErrNone : KErrEof;
}

TInt writeSave(RFs &fs, const TDesC &name, NDS &ds) {
    if (!Platform::saveDirty)
        return KErrNone;
    TFileName tmp(name);
    tmp.Append(_L(".tmp"));
    RFile file;
    TInt err = file.Replace(fs, tmp, EFileWrite);
    if (!err)
        err = file.Write(TPtrC8(ds.GetNDSSave(), ds.GetNDSSaveLength()));
    if (!err)
        err = file.Flush();
    file.Close();
    if (!err)
        err = fs.Replace(tmp, name);
    if (!err)
        Platform::saveDirty = false;
    else
        RDebug::Printf("melonDS save error %d", err);
    return err;
}

TInt run(RFs &fs, Display &display, const TDesC &path, bool &again) {
    Platform::stopped = false;
    display.ResetInput();
    using Card = Cartridge<File>;
    auto source = std::make_unique<Card>();
    auto *reader = source.get();
    TInt size;
    TInt err = source->file.Open(fs, path, size);
    if (err)
        return err;
    auto cart = Card::Load(std::move(source), size);
    if (!cart)
        return KErrNotSupported;
    Recording trace;
    Storage recording;
    if ((err = loadReplay(fs, cart->GetHeader().GameCodeAsU32(), trace, recording)))
        return err;
    const auto *replay =
        trace.count ? reinterpret_cast<const Controller *>(recording.Base()) : nullptr;
    const u32 gameCode = cart->GetHeader().GameCodeAsU32();
    TFileName save;
    save.Copy(path.Left(paths::FolderLength)); // beside the game
    save.AppendFormat(_L("%08x.sav"), cart->GetHeader().GameCodeAsU32());
    RDebug::Printf("melonDS core=%u ROM=%d resident=%u", sizeof(NDS), size, reader->ResidentSize);
    Storage memory;
    if ((err = memory.CreateLocal(sizeof(NDS), sizeof(NDS))))
        return err;
    // New chunks can contain the Symbian allocation fill pattern (0x03).
    memset(memory.Base(), 0, sizeof(NDS));
    std::unique_ptr<NDS, DestroyCore> ds(new (memory.Base()) NDS());
    ds->SetNDSCart(std::move(cart));
    ds->Reset();
    ds->SetupDirectBoot("game.nds");
    TTime clock;
    clock.HomeTime();
    TDateTime dt = clock.DateTime();
    if (replay)
        ds->RTC.SetDateTime(2026, 12, 20, 12, 0, 0);
    else
        ds->RTC.SetDateTime(dt.Year(), dt.Month() + 1, dt.Day() + 1, dt.Hour(), dt.Minute(),
                            dt.Second());
    ds->Start();
    Bench bench(fs, replay ? trace.count : 0);
    if ((err = bench.Resume(*ds)))
        return err;
    if (!replay && (err = loadSave(fs, save, *ds)))
        return err;
    if (!rec::Start())
        return KErrNoMemory;
    if (!raster::Start(ds->GPU)) {
        guard::Log("no GPU renderer");
        return KErrGeneral;
    }
    struct StopRaster {
        ~StopRaster() { raster::Stop(); }
    } stopRaster;
    Platform::saveDirty = false;
    guard::Log("game %08x", gameCode);
    Audio audio;
    Input input;
    display.swapped = !replay && settings.Swapped(gameCode);
    if (!replay)
        display.Orient(Orientation(settings.orientation));
    mic::Allow(false);
    mic::Want(false);
    bool microphone = false, wanted = false;
    Choice choice = Choice::Exit;
    u32 frame = ds->NumFrames, lastFrame = frame, dirtyFrames = 0;
    Report report;
    const bool paced = report.Open(fs, bool(replay));
    if ((err = bench.Open(frame)))
        return err;
    Pacer pacer;
    if (paced) {
        if ((err = pacer.Open()))
            return err;
        pacer.Reset();
    }
    TInt64 last = now();
    int fps = 0;
    while (!Platform::stopped && display.Poll(input)) {
        if (!input.focused || input.menu) {
            audio.Mute(true);
            mic::Allow(false);
            settings.Sync(fs);
            if (!replay && (err = writeSave(fs, save, *ds)))
                return err;
            if (!input.focused) {
                // Come back to the menu, not into the middle of the action
                input.menu = !replay && frame;
                User::After(60000);
            } else {
                input.menu = false;
                if (!frame)
                    continue;
                choice = Menu(fs, display);
                settings.Sync(fs);
                if (choice != Choice::Resume)
                    break;
                choice = Choice::Exit;
            }
            if (paced)
                pacer.Reset();
            last = now();
            report.Restart();
            lastFrame = frame;
            continue;
        }
        if (input.swap && !replay) {
            settings.Swap(fs, gameCode);
            display.swapped = settings.Swapped(gameCode);
            display.ResetInput();
        }
        if (replay && frame < trace.count) {
            const Controller &step = replay[frame];
            input.buttons = step.buttons & 4095;
            input.x = step.y < 192 ? step.x : -1;
            input.y = step.y;
        }
        ds->SetKeyMask(~input.buttons);
        if (input.x >= 0)
            ds->TouchScreen(input.x, input.y);
        else
            ds->ReleaseScreen();
        profile::frame = frame + 1;
        profile::linePhase = frame & 31;
        report.Begin();
        raster::StartTimer();
        u32 lines;
        {
            profile::Timer timer(profile::sample.core);
            lines = ds->RunFrame();
        }
        ++profile::sample.frames;
        if (guard::Lost()) {
            // Neither draw nor delete anything in a broken context: the
            // driver can take the phone down with it. The kernel releases
            // the surface along with the process.
            if (!replay)
                writeSave(fs, save, *ds);
            guard::Log("stopped after a GL error, f=%u", frame + 1);
            User::Exit(KErrGeneral);
        }
        if (reader->failed)
            return KErrEof;
        s16 pcm[2048];
        audio.Mute(replay);
        mic::Allow(!replay && input.record);
        {
            profile::Timer timer(profile::sample.pcm);
            audio.Push(pcm, ds->SPU.ReadOutput(pcm, 1024));
        }
        void *top, *bottom;
        ds->GPU.GetFramebuffers(&top, &bottom);
        if ((err = bench.Dump(frame + 1, top, bottom)))
            return err;
        {
            profile::Timer timer(profile::sample.present);
            if (!display.Draw(top, bottom, input, fps))
                return KErrGeneral;
        }
        raster::EndTimer();
        ++frame;
        report.End(frame);
        if ((err = bench.Done(*ds, frame)))
            return err;
        const bool finished = replay && frame == trace.count;
        report.Frame(frame, finished);
        if (finished) {
            compose::Download(top, bottom);
            const u32 checksum = ScreenCRC(top, bottom);
            RDebug::Printf("melonDS RAM frame=%u crc=%08x", frame, CRC32(ds->MainRAM, 4194304));
            RDebug::Printf("melonDS test frame=%u crc=%08x expected=%08x %s", frame, checksum,
                           trace.checksum, checksum == trace.checksum ? "PASS" : "FAIL");
        }
        if (!replay && Platform::saveDirty && ++dirtyFrames >= 60) {
            if ((err = writeSave(fs, save, *ds)))
                return err;
            dirtyFrames = 0;
        }
        auto t = now();
        if (t - last >= 2000000 || frame == 1) {
            fps = (frame - lastFrame) * 10000000LL / std::max<TInt64>(1, t - last);
            RDebug::Printf("melonDS frame=%u DS=%u fps10=%d reads=%u pc9=%08x pc7=%08x", frame,
                           ds->NumFrames, fps, reader->misses, ds->ARM9.R[15], ds->ARM7.R[15]);
            if (report.Brief(frame, fps, reader->misses)) {
                const auto delay = audio.Measure();
                guard::Note("sound buffer=%u waiting=%u ms given=%u played=%u dry=%u", delay.request,
                            delay.waiting, delay.given, delay.played, delay.dry);
            }
            if (const auto state = mic::Status(); state.live != microphone || state.wanted != wanted || (state.error && frame % 1200 < 120)) {
                microphone = state.live;
                wanted = state.wanted;
                guard::Log("microphone wanted=%d live=%d rate=%d error=%d", state.wanted, state.live, state.rate, state.error);
            }
            lastFrame = frame;
            last = t;
        }
        if (paced) {
            const u32 delay = pacer.Delay(lines);
            const u32 request = pacer.Request(delay);
            if (request && (err = pacer.Wait(request)))
                return err;
        }
    }
    settings.Sync(fs);
    again = (choice == Choice::Library || Platform::stopped) && !replay;
    return replay ? KErrNone : writeSave(fs, save, *ds);
}
} // namespace
} // namespace belle

int main() {
    RDebug::Printf("melonDS starting");
    belle::Display display;
    if (!display.Init()) {
        RDebug::Printf("melonDS display failed");
        return KErrGeneral;
    }
    RFs fs;
    TInt err = fs.Connect();
    if (err)
        return err;
    belle::paths::Open(fs);
    belle::guard::Open();
    display.Capture(true);
    belle::watch::Thread("main", RThread().Id(), true);
    belle::watch::Allocations();
    // One large arena, see the address budget in CMakeLists.txt
    if (mi_reserve_os_memory(64 << 20, false, false))
        belle::guard::Log("no address space for the arena");
#ifdef MELONDS_DIAGNOSTICS
    belle::guard::Describe();
#endif
    if (!belle::ui::Open(fs))
        RDebug::Printf("melonDS has no font");
#ifdef MELONDS_DIAGNOSTICS
    {
        belle::guard::Proving proving;
        if (belle::guard::Fresh())
            belle::Notice(display, "Checking the graphics driver");
        belle::raster::Prove();
        belle::compose::Prove();
    }
    belle::compose::CheckBytes();
    belle::compose::MeasureObjects();
#endif
    TEntry trace;
    const bool regression = fs.Entry(belle::paths::Private(belle::ReplayName), trace) == KErrNone;
    if (!regression)
        belle::settings.Load(fs);
    belle::volume::Set(belle::settings.volume);
    TFileName chosen(belle::paths::Data(_L("game.nds")));
    for (;;) {
        if (!regression) {
            display.Orient(belle::Orientation::Auto); // only games keep to one way
            err = belle::Library(fs, display, chosen);
            if (err == KErrCancel) {
                err = KErrNone;
                break;
            }
            if (err)
                break;
        }
        bool again = false;
        err = belle::run(fs, display, chosen, again);
        belle::rec::Stop();
        if (!err) {
            if (again)
                continue;
            break;
        }
        RDebug::Printf("melonDS game error %d", err);
        if (regression)
            break;
        const char *reason = "The game could not be read.";
        if (err == KErrNotFound || err == KErrPathNotFound)
            reason = "The file is no longer there.";
        if (err == KErrNotSupported)
            reason = "This is not a Nintendo DS game.";
        if (err == KErrCorrupt)
            reason = "Its save file has the wrong size.\nMove it out of the melonds folder to start anew.";
        if (err == KErrNoMemory)
            reason = "Not enough memory.\nClose other apps and try again.";
        if (err == KErrDiskFull)
            reason = "The save could not be written.\nThe drive is full.";
        if (!belle::Message(display, "Can't play this game", reason)) {
            err = KErrNone;
            break;
        }
    }
    belle::ui::Close();
    fs.Close();
    belle::guard::Close();
    RDebug::Printf("melonDS exit %d", err);
    return err;
}
