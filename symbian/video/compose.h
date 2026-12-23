// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"

namespace melonDS {
class GPU;
}
namespace belle::compose {
bool Start(melonDS::GPU &gpu);
void Stop();
void Prove(); // tries the shaders on a new phone, see guard.h
void Begin();
bool Sprites(unsigned engine, int dirtyFirst, int dirtyLast);
const melonDS::u16 *SpriteState(unsigned engine, unsigned &disp);
bool Line(unsigned engine, unsigned line, const melonDS::u32 *sprites, const melonDS::u8 *window);
// Appends a line without any new state to the batches of both engines.
bool SkipLine(unsigned line);
// This frame captures engine A on the GPU; the VRAM bank is out of date.
bool Capturing();
// Whether a complete capture of this VRAM bank exists only on the GPU.
bool Held(unsigned bank);
// Writes a bank back that a capture has left on the GPU. Call it before the
// CPU, a texture or the ARM7 can see its contents.
void ReleaseCapture(unsigned bank);
void Finish();
unsigned Screen(unsigned screen, const void *cpu);
void Download(void *top, void *bottom);
} // namespace belle::compose
