// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "NDS.h"
#include "files.h"

// What a replay can do in a build with MELONDS_BENCH_CHECKPOINT: start from a
// snapshot, leave snapshots, dump pictures and mark frames for a profiler. See
// docs/development.md. Other builds contain nothing of it.
namespace belle {
#ifdef MELONDS_BENCH_CHECKPOINT
class Bench {
    using u32 = melonDS::u32;
    RFs &fs;
    RFile pixels;
    const u32 count; // frames of the replay, 0 in normal play
    bool tracing = false, dump = false;
    u32 first = 0, last = ~0u, step = 1, dumped = 0;
    u32 checkpoints[16]{};

    template <unsigned n> void Text(const TDesC &name, char (&out)[n]) {
        RFile file;
        TBuf8<n - 1> text;
        if (file.Open(fs, paths::Data(name), EFileRead | EFileShareAny) == KErrNone) {
            if (file.Read(text) == KErrNone)
                memcpy(out, text.Ptr(), text.Length());
            file.Close();
        }
    }
    TInt Save(melonDS::NDS &ds, u32 frame) {
        melonDS::Savestate state;
        if (state.Error || !ds.DoSavestate(&state) || state.Error)
            return KErrCorrupt;
        TFileName path;
        path.Copy(paths::Private(KNullDesC));
        path.AppendFormat(_L("save-%u.mln"), frame);
        RFile out;
        TInt err = out.Replace(fs, path, EFileWrite | EFileShareAny);
        const auto *p = static_cast<const TUint8 *>(state.Buffer());
        // One huge write comes out truncated
        for (u32 left = state.Length(); !err && left;) {
            const u32 n = std::min<u32>(left, 256 * 1024);
            err = out.Write(TPtrC8(p, n));
            p += n;
            left -= n;
        }
        out.Close();
        RDebug::Printf("melonDS state f=%u err=%d", frame, err);
        return err;
    }

public:
    Bench(RFs &fs, u32 count) : fs(fs), count(count) {}
    ~Bench() { pixels.Close(); }

    TInt Resume(melonDS::NDS &ds) {
        File file;
        TInt len;
        if (!count || file.Open(fs, paths::Private(_L("bench.mln")), len) != KErrNone)
            return KErrNone;
        Storage buf;
        if (len < 16 || len > melonDS::Savestate::DEFAULT_SIZE || buf.CreateLocal(len, len) != KErrNone ||
            !file.Read(0, buf.Base(), len))
            return KErrCorrupt;
        melonDS::Savestate state(buf.Base(), len, false);
        if (state.Error || !ds.DoSavestate(&state) || state.Error || ds.NumFrames >= count)
            return KErrCorrupt;
        RDebug::Printf("melonDS bench resume=%u", ds.NumFrames);
        return KErrNone;
    }
    TInt Open(u32 frame) {
        if (!count)
            return KErrNone;
        tracing = Exists(fs, paths::Data(_L("armstats.on")));
        dump = Exists(fs, paths::Data(_L("frames.on")));
        char range[33]{}, list[161]{};
        Text(_L("frames.on"), range);
        unsigned a = 0, b = 0, c = 1;
        if (sscanf(range, "%u,%u,%u", &a, &b, &c) >= 2 && c) {
            first = a;
            last = b;
            step = c;
        }
        Text(_L("save.on"), list);
        const char *p = list;
        for (u32 i = 0; i < 16 && *p; ++i) {
            char *end;
            checkpoints[i] = std::strtoul(p, &end, 10);
            p = *end ? end + 1 : end;
        }
        if (tracing)
            RDebug::Printf("melonDS mark f=%u", frame);
        return dump ? pixels.Replace(fs, paths::Private(_L("frames.rgb")), EFileWrite | EFileShareAny) : KErrNone;
    }
    // Both screens at their own size, without the keys. Reads them back, so
    // never use it while measuring.
    TInt Dump(u32 number, void *top, void *bottom) {
        if (!dump || number > count || number < first || number > last || (number - first) % step)
            return KErrNone;
        TInt err;
        // Offsets are signed 32-bit numbers on Belle, so stay below 2 GiB.
        if (dumped && dumped % 5000 == 0) {
            pixels.Close();
            TFileName path;
            path.Copy(paths::Private(KNullDesC));
            path.AppendFormat(_L("frames-%02u.rgb"), dumped / 5000);
            if ((err = pixels.Replace(fs, path, EFileWrite | EFileShareAny)))
                return err;
        }
        ++dumped;
        compose::Download(top, bottom);
        if ((err = pixels.Write(TPtrC8(reinterpret_cast<const TUint8 *>(&number), 4))))
            return err;
        for (const void *src : {top, bottom})
            if ((err = pixels.Write(TPtrC8(static_cast<const TUint8 *>(src), 256 * 192 * 4))))
                return err;
        return KErrNone;
    }
    TInt Done(melonDS::NDS &ds, u32 frame) {
        TInt err;
        for (u32 number : checkpoints)
            if (number == frame && (err = Save(ds, frame)))
                return err;
        if (tracing && frame <= count) {
            RDebug::Printf("melonDS mark f=%u", frame);
            if (!(frame % 120) || frame == count)
                rec::Log(frame);
            if (frame == count)
                rec::Map();
        }
        return KErrNone;
    }
};
#else
struct Bench {
    Bench(RFs &, melonDS::u32) {}
    TInt Resume(melonDS::NDS &) { return KErrNone; }
    TInt Open(melonDS::u32) { return KErrNone; }
    TInt Dump(melonDS::u32, void *, void *) { return KErrNone; }
    TInt Done(melonDS::NDS &, melonDS::u32) { return KErrNone; }
};
#endif
} // namespace belle
