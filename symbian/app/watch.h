// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <e32std.h>

// Tells the log why a thread ended. A panic or an exception in a library leaves
// no other trace on the phone.
namespace belle::watch {
#ifdef MELONDS_DIAGNOSTICS
// The process ends with the thread if it is the main one. The name must stay.
void Thread(const char *name, TThreadId id, bool main);
// Writes the registers of an exception and the calls that led to it.
void Fault(TUint32 type, TUint32 address, const TUint32 *registers);
// Writes how much memory is in use, if that changed by a megabyte.
void Memory(bool always = false);
// Lets the log say which allocation fails. After that, new ends the thread
// without any other trace.
void Allocations();
#else
inline void Thread(const char *, TThreadId, bool) {}
inline void Fault(TUint32, TUint32, const TUint32 *) {}
inline void Memory(bool = false) {}
inline void Allocations() {}
#endif
} // namespace belle::watch
