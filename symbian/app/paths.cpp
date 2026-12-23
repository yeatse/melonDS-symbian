// SPDX-License-Identifier: GPL-3.0-or-later
#include "paths.h"
#include <e32debug.h>
#include <e32std.h>

namespace belle::paths {
namespace {
TInt program = EDriveC, data = EDriveC;
TFileName buffer;

bool pick(RFs &fs, const TDriveList &drives, bool create) {
    // The internal memory comes last: a computer does not see it over USB
    auto fits = [&](TInt drive) {
        if (!drives[drive]) return false;
        TEntry entry;
        const TInt err = create ? fs.MkDir(Games(drive, KNullDesC))
                                : fs.Entry(Games(drive, KNullDesC).Left(FolderLength - 1), entry);
        if (err) return false;
        data = drive;
        return true;
    };
    if (program != EDriveC && fits(program)) return true;
    for (TInt drive = EDriveE; drive < EDriveZ; ++drive)
        if (fits(drive)) return true;
    return fits(EDriveC);
}
} // namespace

const TDesC &Games(TInt drive, const TDesC &name) {
    buffer.Format(_L("%c:\\melonds\\"), 'A' + drive);
    buffer.Append(name);
    return buffer;
}
const TDesC &Data(const TDesC &name) { return Games(data, name); }
const TDesC &Private(const TDesC &name) {
    buffer.Format(_L("%c:\\private\\e23d5408\\"), 'A' + program);
    buffer.Append(name);
    return buffer;
}

void Open(RFs &fs) {
    const TFileName self = RProcess().FileName();
    TInt drive;
    if (self.Length() > 1 && self[1] == ':' && !RFs::CharToDrive(self[0], drive) && drive != EDriveZ)
        program = drive;
    fs.CreatePrivatePath(program); // fails harmlessly if it exists
    TDriveList drives;
    if (fs.DriveList(drives) || (!pick(fs, drives, false) && !pick(fs, drives, true)))
        data = program;
    RDebug::Printf("melonDS program on %c: data on %c:", 'A' + program, 'A' + data);
}
} // namespace belle::paths
