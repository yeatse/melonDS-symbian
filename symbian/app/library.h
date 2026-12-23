// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <f32file.h>
namespace belle {
class Display;
// Lists the games and waits for a choice. KErrCancel leaves the program.
TInt Library(RFs &fs, Display &display, TFileName &chosen);
} // namespace belle
