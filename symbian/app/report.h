// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "files.h"
#include "paths.h"
#include "profile.h"
#include "../video/guard.h"
#include "watch.h"
#include <e32debug.h>
#include <algorithm>
#include <cstdio>
#include <iterator>

namespace belle {
#ifndef MELONDS_DIAGNOSTICS
struct Report {
    bool Open(RFs &, bool) { return true; }
    void Restart() {}
    void Frame(u32, bool) {}
    void Begin() {}
    void End(u32) {}
    bool Brief(u32, int, u32) { return false; }
};
#else
// Turns the counters of profile::sample into log lines and perf.csv.
class Report {
    using u32 = melonDS::u32;
    RFile csv;
    bool file = false, speed = false;
    TInt64 start = 0;
    // The first frames of each period that took much longer than others
    struct Slow {
        u32 frame, total;
        profile::Sample sample;
    } slow[6];
    u32 slowCount = 0, began = 0;
    profile::Sample before;

    static TInt64 Now() {
        TTime time;
        time.UniversalTime();
        return time.Int64();
    }
    void Detailed(u32 frame, u32 elapsed) {
        const auto &p = profile::sample;
        const u32 n = p.frames;
        RDebug::Printf("melonDS perf f=%u n=%u core=%u line=%u raster=%u present=%u pcm=%u", frame, n,
                       p.core / n, p.lines * 32 / n, p.raster / n, p.present / n, p.pcm / n);
        RDebug::Printf("melonDS gpu f=%u redraw=%u polys=%u gl=%u draws=%u up=%u read=%u reuse=%u sw=%u cap=%u",
                       frame, p.redraw, p.polygons, p.glFrames, p.draws, p.uploads, p.readback / n, p.reused,
                       p.fallback, p.captured);
        RDebug::Printf("melonDS sample f=%u elapsed=%u", frame, elapsed);
        RDebug::Printf("melonDS mix f=%u reads=%u batches=%u gpu=%u cpu=%u rows=%u sprites=%u", frame, p.reads,
                       p.batches, p.lines2D, p.cpuLines, p.tileRows, p.sprites);
        RDebug::Printf("melonDS layers f=%u reuse=%u pad=%u swap=%u", frame, p.reusedBatches, p.padBytes,
                       p.swap / n);
        RDebug::Printf("melonDS reasons f=%u capture=%u blank=%u vcount=%u scene=%u mode=%u effect=%u bitmap=%u",
                       frame, p.reason2D[0], p.reason2D[1], p.reason2D[2], p.reason2D[3], p.reason2D[4],
                       p.reason2D[5], p.clearBitmap);
        if (!file)
            return;
        const u32 values[] = {
            frame, n, elapsed, p.core / n, p.lines * 32 / n, p.raster / n, p.present / n, p.pcm / n,
            p.glFrames, p.draws, p.uploads, p.readback / n, p.fallback, p.reused, p.reads, p.batches,
            p.lines2D, p.cpuLines, p.tileRows, p.sprites, p.softBytes, p.reusedBatches, p.reusedRows,
            p.padBytes, p.swap / n, p.texBytes, p.objBytes, p.bgBytes, p.auxBytes, p.switches, p.timed,
            p.gpuUs, p.displayBytes, p.vertices};
        char row[640];
        int len = 0;
        for (const u32 v : values)
            len += std::snprintf(row + len, sizeof(row) - len, len ? ",%u" : "%u", v);
        len += std::snprintf(row + len, sizeof(row) - len, "\r\n");
        csv.Write(TPtrC8(reinterpret_cast<const TUint8 *>(row), len));
    }

public:
    ~Report() { csv.Close(); }

    // Returns whether the game runs at its own pace. With speed.on, a replay
    // runs as fast as it can.
    bool Open(RFs &fs, bool replay) {
        const bool wanted = Exists(fs, paths::Data(_L("profile.on")));
        speed = replay && !wanted && Exists(fs, paths::Data(_L("speed.on")));
        if (wanted) {
            const TInt err = csv.Replace(fs, paths::Data(_L("perf.csv")), EFileWrite | EFileShareAny);
            file = !err;
            if (err)
                RDebug::Printf("melonDS profile file error %d", err);
        }
        if (file)
            csv.Write(_L8("frame,n,wall_us,core_us,line_us,raster_us,present_us,pcm_us,gl,draws,textures,"
                          "read_us,sw,reused_screens,reads,batches,gpu_lines,cpu_lines,tile_rows,"
                          "sprite_batches,soft_bytes,reused_batches,reused_rows,pad_bytes,swap_us,tex_bytes,"
                          "obj_bytes,bg_bytes,aux_bytes,fbo_switches,timer_samples,gpu_us,screen_bytes,"
                          "vertices\r\n"));
        profile::enabled = !speed && (replay || wanted);
        profile::timing = !speed;
        Restart();
        return !speed;
    }
    // After a pause
    void Restart() {
        start = Now();
        slowCount = 0;
        profile::sample = {};
    }
    void Frame(u32 frame, bool last) {
        if ((!speed && !profile::enabled) || (frame % 120 && !last))
            return;
        const u32 elapsed = u32(Now() - start);
        if (speed)
            RDebug::Printf("melonDS speed f=%u frames=%u elapsed=%u", frame, profile::sample.frames, elapsed);
        else
            Detailed(frame, elapsed);
        Restart();
    }
    void Begin() {
        began = profile::Clock();
        before = profile::sample;
    }
    void End(u32 frame) {
        const u32 total = profile::Clock() - began;
        if (total < 25000)
            return;
        if (slowCount < std::size(slow)) {
            Slow &s = slow[slowCount] = {frame, total, profile::sample};
            // Every member is a counter.
            auto *to = reinterpret_cast<profile::Counter *>(&s.sample);
            const auto *from = reinterpret_cast<const profile::Counter *>(&before);
            for (u32 i = 0; i < sizeof(s.sample) / sizeof(*to); ++i)
                to[i] -= from[i];
        }
        ++slowCount;
    }
    // One line of log.txt every two seconds, in microseconds per frame.
    // Returns whether it wrote one.
    bool Brief(u32 frame, int fps, u32 misses) {
        if (speed || profile::enabled)
            return false;
        const auto &p = profile::sample;
        const u32 n = std::max<u32>(1, p.frames);
        guard::Note("f=%u fps10=%d core=%u line=%u raster=%u read=%u present=%u swap=%u "
                    "pcm=%u gl=%u draws=%u batches=%u cpu=%u reads=%u rom=%u verts=%u tex=%u texkb=%u geo=%u vbo=%u mix=%u up=%u area=%u",
                    frame, fps, p.core / n, p.lines * 32 / n, p.raster / n, p.readback / n, p.present / n,
                    p.swap / n, p.pcm / n, p.glFrames, p.draws, p.batches, p.cpuLines, p.reads, misses,
                    p.vertices, p.uploads, p.texBytes >> 10, p.geometry / n, p.vertexUpload / n, p.mix / n,
                    u32(p.bgBytes + p.objBytes) >> 10, u32(p.area) / (256 * 192 / 100) / n);
        for (u32 i = 0; i < std::min<u32>(slowCount, std::size(slow)); ++i) {
            const auto &s = slow[i].sample;
            guard::Note("slow f=%u of %u total=%u core=%u raster=%u geo=%u vbo=%u mix=%u present=%u swap=%u draws=%u "
                        "batches=%u sprites=%u tex=%u texkb=%u up=%u aux=%u pad=%u reads=%u area=%u",
                        slow[i].frame, slowCount, slow[i].total, s.core, s.raster, s.geometry, s.vertexUpload, s.mix,
                        s.present, s.swap, s.draws, s.batches, s.sprites, s.uploads, s.texBytes >> 10,
                        u32(s.bgBytes + s.objBytes) >> 10, s.auxBytes >> 10, s.padBytes >> 10, s.reads,
                        s.area / (256 * 192 / 100));
        }
        watch::Memory();
        slowCount = 0;
        profile::sample = {};
        return true;
    }
};
#endif
} // namespace belle
