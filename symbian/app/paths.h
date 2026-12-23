// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <f32file.h>
// Nothing is tied to a drive: the phone may have a mass memory, a memory card
// or both, and the installer lets the user choose.
namespace belle::paths {
void Open(RFs &fs);
// Full names of files. Valid until the next call, for the main thread only.
// Data: the melonds folder which holds the logs, options and font.
const TDesC &Data(const TDesC &name);
// Private: the private folder on the drive of the program.
const TDesC &Private(const TDesC &name);
// The melonds folder of a drive. All of them may hold games, each with its
// save beside it.
constexpr int FolderLength = 11;
const TDesC &Games(TInt drive, const TDesC &name);
} // namespace belle::paths
