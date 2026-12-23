// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"
namespace melonDS {
class GPU;
} // namespace melonDS
namespace belle::raster {
// All entry points run on the thread owning the EGL context.
bool Start(melonDS::GPU &gpu);
// Tries the shaders on a new phone, see guard.h.
void Prove();
void CheckColors(); // logs which colors the GPU gets wrong
void Stop();
void StartTimer();
void EndTimer();
unsigned Target();
// The same name, after any pending CPU image has been uploaded.
unsigned Texture();
void EnsurePixels();
void UploadSoftware(const melonDS::u32 *colors, unsigned pitch);
int Encoding();
unsigned Revision();
bool UpdateTextures();
bool Render(melonDS::u32 *first, unsigned stride);
} // namespace belle::raster
