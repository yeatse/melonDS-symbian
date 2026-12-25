// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"
#include <initializer_list>

// The phone's GL driver can report GL_OUT_OF_MEMORY at the first draw of a
// program that linked, and submitting more work afterwards can hang the whole
// device. Every shader is therefore drawn once before the library opens. If one
// fails, its source and all that is known about it go to badshader.txt and the
// process ends on the spot. A journal on disk names a shader or GPU stage before
// its first use, so that the log also explains a phone that hung.
// Without MELONDS_DIAGNOSTICS there are no files and no trials, only the end of
// the process if the driver refuses a shader.
namespace belle::guard {
enum Stage : unsigned {
    Present,
    Mixer,    // layers of the 2D engines
    Sprites,
    Readback,
    Triangles,
    Feedback, // display capture blended with the previous frame
    Capture,  // display capture that the other screen shows
    Count
};
// Blend states a shader is used with. The GPU blends in the shader, so each of
// them can be the one that does not fit.
enum Blending : unsigned { Opaque, Associated, Layers, Weighted };
// Builds a program and binds the attributes in the order given. A shader the
// journal does not know is tried first. Does not return if the driver refuses
// it now or did so in an earlier run.
unsigned Link(const char *title, const char *vertex, const char *fragment,
              std::initializer_list<const char *> attributes, Blending blending = Opaque);
#ifdef MELONDS_DIAGNOSTICS
// Opens the journal and the log in the melonds folder. Call once per process.
void Open();
void Close();
// While one of these exists, Link only tries what the journal does not know and
// returns 0.
struct Proving {
    Proving();
    ~Proving();
};
// No shader has been tried on this phone.
bool Fresh();
// Bracket the GL work of one stage. Outside a trial neither does anything
// except count the use.
void Begin(Stage stage);
void End(Stage stage);
// The stage at work, for reports of a crash
const char *Place();
void Log(const char *format, ...) __attribute__((format(printf, 1, 2)));
// For the main thread while a game runs: the line is written without waiting for
// the card. Lines from Log still come behind these.
void Note(const char *format, ...) __attribute__((format(printf, 1, 2)));
// Identify the driver and measure the basic costs which an emulator hides.
void Describe();
#else
inline void Open() {}
inline void Close() {}
inline void Begin(Stage) {}
inline void End(Stage) {}
template <class... T> void Log(const char *, const T &...) {}
template <class... T> void Note(const char *, const T &...) {}
#endif
// A trial of a stage ended with a GL error. Nothing may be submitted once this
// is set. Nothing asks for errors later, as that waits for the GPU.
bool Lost();

struct Use {
    Stage stage;
    explicit Use(Stage stage) : stage(stage) { Begin(stage); }
    ~Use() { End(stage); }
};
} // namespace belle::guard
