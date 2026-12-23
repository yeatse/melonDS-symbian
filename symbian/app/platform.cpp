// SPDX-License-Identifier: GPL-3.0-or-later
#include "Platform.h"
#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#ifdef __SYMBIAN32__
#include <e32debug.h>
#include "audio.h"
#endif

namespace melonDS::Platform {
bool stopped = false;
bool saveDirty = false;

void SignalStop(StopReason reason, void*) {
    stopped = true;
    Log(Error, "DS stopped (%d)", (int)reason);
}

void Log(LogLevel level, const char* format, ...) {
    if (level == Debug) return;
    va_list ap;
    va_start(ap, format);
#ifdef __SYMBIAN32__
    char line[180];
    vsnprintf(line, sizeof(line), format, ap);
    RDebug::Printf("melonDS %s", line);
#else
    vfprintf(stderr, format, ap);
#endif
    va_end(ap);
}

void WriteNDSSave(const u8*, u32, u32, u32, void*) { saveDirty = true; }
void WriteGBASave(const u8*, u32, u32, u32, void*) {}
void WriteFirmware(const Firmware&, u32, u32, void*) {}
void WriteDateTime(int, int, int, int, int, int, void*) {}

// The core and renderer share one thread. A consumer only sees copied PCM.
Mutex* Mutex_Create() { return nullptr; }
void Mutex_Free(Mutex*) {}
void Mutex_Lock(Mutex*) {}
void Mutex_Unlock(Mutex*) {}
Semaphore* Semaphore_Create() { return nullptr; }
void Semaphore_Free(Semaphore*) {}
void Semaphore_Reset(Semaphore*) {}
void Semaphore_Wait(Semaphore*) { std::abort(); }
void Semaphore_Post(Semaphore*, int) { std::abort(); }
Thread* Thread_Create(std::function<void()>) { std::abort(); }
void Thread_Free(Thread*) {}
void Thread_Wait(Thread*) { std::abort(); }

void MP_Begin(void*) {}
void MP_End(void*) {}
int MP_SendPacket(u8*, int, u64, void*) { return 0; }
int MP_RecvPacket(u8*, u64*, void*) { return 0; }
int MP_SendCmd(u8*, int, u64, void*) { return 0; }
int MP_SendReply(u8*, int, u64, u16, void*) { return 0; }
int MP_SendAck(u8*, int, u64, void*) { return 0; }
int MP_RecvHostPacket(u8*, u64*, void*) { return 0; }
u16 MP_RecvReplies(u8*, u64, u16, void*) { return 0; }
int Net_SendPacket(u8*, int, void*) { return 0; }
int Net_RecvPacket(u8*, void*) { return 0; }
#ifdef __SYMBIAN32__
void Mic_Start(void*) { belle::mic::Want(true); }
void Mic_Stop(void*) { belle::mic::Want(false); }
int Mic_ReadInput(s16* out, int count, void*) { return belle::mic::Read(out, count); }
#else
void Mic_Start(void*) {}
void Mic_Stop(void*) {}
int Mic_ReadInput(s16*, int, void*) { return 0; }
#endif
bool Addon_KeyDown(KeyType, void*) { return false; }
void Addon_RumbleStart(u32, void*) {}
void Addon_RumbleStop(void*) {}
float Addon_MotionQuery(MotionQueryType, void*) { return 0; }
} // namespace melonDS::Platform

#ifndef __SYMBIAN32__
namespace melonDS::Platform {
struct FileHandle {
    FILE* fp;
};
u64 FileLength(FileHandle* f) {
    auto saved = ftell(f->fp);
    fseek(f->fp, 0, SEEK_END);
    auto size = ftell(f->fp);
    fseek(f->fp, saved, SEEK_SET);
    return size;
}
void FileRewind(FileHandle* f) { rewind(f->fp); }
u64 FileRead(void* p, u64 size, u64 count, FileHandle* f) { return fread(p, size, count, f->fp); }
} // namespace melonDS::Platform
#endif
