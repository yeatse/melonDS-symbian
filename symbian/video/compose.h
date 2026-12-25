// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"

namespace melonDS {
class GPU;
}
namespace belle::compose {
bool Start(melonDS::GPU &gpu);
void Stop();
void MeasureObjects(); // logs what they cost the GPU
void CheckBytes(); // logs which bytes the GPU gets wrong
void Prove(); // tries the shaders on a new phone, see guard.h
void Begin();
// Call it before the changes of object tiles are taken over.
void PrepareSprites(unsigned engine);
// Whether memory or its mapping changed, and the rows whose copy did
bool Sprites(unsigned engine, bool changed, const melonDS::u32 *rows);
const melonDS::u16 *SpriteState(unsigned engine, unsigned &disp);
bool Line(unsigned engine, unsigned line, const melonDS::u32 *sprites, const melonDS::u8 *window);
// Appends a line without any new state to the batches of both engines.
bool SkipLine(unsigned line);
// Also moves the windows of both engines on to the line behind these.
bool SkipLines(unsigned line, unsigned count);
// This frame captures engine A on the GPU; the VRAM bank is out of date.
bool Capturing();
// Whether a complete capture of this VRAM bank exists only on the GPU.
bool Held(unsigned bank);
// Removes the rows of held banks from a set of changes, 16 KiB per page.
void DropHeld(const melonDS::u32 *map, melonDS::u64 *rows, unsigned pages);
// Writes a bank back that a capture has left on the GPU. Call it before the
// CPU, a texture or the ARM7 can see its contents.
void ReleaseCapture(unsigned bank);
void Finish();
unsigned Screen(unsigned screen, const void *cpu);
void Download(void *top, void *bottom);
} // namespace belle::compose
