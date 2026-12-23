// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "types.h"
#include <e32std.h>
#include <f32file.h>

namespace belle {
struct Storage : RChunk {
    ~Storage() { Close(); }
};
class File {
    RFile handle;

public:
    ~File() { handle.Close(); }
    TInt Open(RFs &fs, const TDesC &path, TInt &length) {
        TInt err = handle.Open(fs, path, EFileRead | EFileShareReadersOnly);
        return err ? err : handle.Size(length);
    }
    bool Read(melonDS::u32 offset, void *out, melonDS::u32 size) {
        TPtr8 bytes(static_cast<TUint8 *>(out), size);
        return handle.Read(offset, bytes, size) == KErrNone && bytes.Length() == static_cast<TInt>(size);
    }
};
inline bool Exists(RFs &fs, const TDesC &path) {
    TEntry entry;
    return fs.Entry(path, entry) == KErrNone;
}
} // namespace belle
