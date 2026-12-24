// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio.h"
#include "stretch.h"
#include "watch.h"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <e32base.h>
#include <e32debug.h>
#include <guest_pcm16.h>
#include <guest_volume_keys.h>
#include <mmf/common/mmffourcc.h>
#include <mmf/server/mmfdatabuffer.h>
#include <mmf/server/sounddevice.h>

namespace belle {
namespace volume {
namespace {
constexpr int Steps = 10;
// A press may arrive both ways. All in one word: 0..3 level, 4 source,
// 5 direction, 6 shown, 7..31 time in ms.
constexpr unsigned TimeMask = 0x1ffffff;
std::atomic<unsigned> state{2};

unsigned milliseconds() {
    TTime t;
    t.UniversalTime();
    return unsigned(t.Int64() / 1000) & TimeMask;
}
void change(int direction, unsigned source) {
    const unsigned time = milliseconds(), up = direction > 0;
    unsigned old = state.load(), next;
    do {
        if ((old & 64) && (old >> 4 & 1) != source && (old >> 5 & 1) == up &&
            ((time - (old >> 7)) & TimeMask) < 120)
            return;
        next = time << 7 | 64 | up << 5 | source << 4 |
               unsigned(std::clamp(int(old & 15) + direction, 0, Steps));
    } while (!state.compare_exchange_weak(old, next));
}
} // namespace

void Set(int level) { state.store(std::clamp(level, 0, Steps)); }
int Level() { return state.load(std::memory_order_relaxed) & 15; }
void Key(int direction) { change(direction, 0); }
int Shown() {
    unsigned word = state.load(std::memory_order_relaxed);
    if (!(word & 64)) return -1;
    if (((milliseconds() - (word >> 7)) & TimeMask) < 1400) return word & 15;
    state.compare_exchange_strong(word, word & 15);
    return -1;
}
} // namespace volume

namespace mic {
namespace {
constexpr unsigned Capacity = 16384; // about a second at 16 kHz
std::int16_t ring[Capacity];
std::atomic<unsigned> head{0}, tail{0}, rate{0}, block{0};
std::atomic<bool> allowed{false}, wanted{false}, live{false}, recent{false};
std::atomic<int> error{0};
unsigned fraction = 0;
bool filled = false;
} // namespace

void Allow(bool on) { allowed.store(on, std::memory_order_relaxed); }
void Want(bool on) { wanted.store(on, std::memory_order_relaxed); }
State Status() {
    return {int(rate.load(std::memory_order_relaxed)), error.load(std::memory_order_relaxed),
            live.load(std::memory_order_relaxed), recent.load(std::memory_order_relaxed)};
}

int Read(std::int16_t* out, int count) {
    unsigned pos = tail.load(std::memory_order_relaxed);
    const unsigned end = head.load(std::memory_order_acquire);
    const unsigned hz = rate.load(std::memory_order_relaxed);
    // The device delivers whole blocks. Start more than one behind, follow
    // small differences of the clocks by reading a little faster or slower,
    // and jump after the game ran much slower than the microphone.
    const unsigned size = block.load(std::memory_order_relaxed);
    if (!live.load(std::memory_order_relaxed) || !allowed.load(std::memory_order_relaxed)) {
        pos = end;
        filled = false;
    } else if (!filled && size && end - pos >= size + size / 2)
        filled = true;
    if (end - pos > size * 3 + 1024) pos = end - size - size / 2;
    int i = 0;
    if (filled) {
        unsigned step = (hz << 14) / 47605;
        if (end - pos < size / 3) step -= step / 24;
        if (end - pos > size * 2) step += step / 24;
        for (; i < count && end - pos > 1; ++i) {
            const int a = ring[pos % Capacity], b = ring[(pos + 1) % Capacity];
            out[i] = a + (((b - a) * int(fraction >> 1)) >> 13);
            fraction += step;
            pos += fraction >> 14;
            fraction &= 16383;
        }
        if (i < count) filled = false;
    }
    std::fill(out + i, out + count, 0);
    tail.store(pos, std::memory_order_release);
    return count;
}

// Lives on the audio thread. Opening the device takes a while and must not
// stop the game.
struct Recorder final : MDevSoundObserver {
    CMMFDevSound* device = nullptr;
    symbian::Pcm16Format format{};
    int idle = 0;
    bool failed = false;

    ~Recorder() { Close(); }
    void Close() {
        if (device) {
            device->Stop();
            delete device;
        }
        device = nullptr;
        live.store(false);
    }
    // Ten times a second. A game may sample in bursts, so close late.
    void Check() {
        idle = wanted.load() ? 0 : idle + 1;
        const bool lately = idle <= 20, want = allowed.load() && !idle;
        recent.store(lately, std::memory_order_relaxed);
        if (failed) Close();
        if (!want) {
            failed = false;
            if (device && (!lately || !allowed.load())) Close();
        } else if (!device && !failed) {
            TRAPD(err, device = CMMFDevSound::NewL();
                  device->InitializeL(*this, TFourCC(KMMFFourCCCodePCM16), EMMFStateRecording));
            if (err) Fail(err);
        }
    }
    void Fail(TInt err) {
        RDebug::Printf("melonDS microphone error %d", err);
        error.store(err);
        failed = true; // until the game or the user asks again
        live.store(false);
    }
    void Record() {
        device->SetGain(device->MaxGain());
        TRAPD(err, device->RecordInitL());
        if (err) return Fail(err);
        error.store(0);
        live.store(true);
    }
    void InitializeComplete(TInt err) override {
        const int rates[] = {16000, 22050, 8000, 11025, 32000, 44100, 48000};
        if (!err) err = symbian::ConfigurePcm16(device, rates, &format);
        if (err) return Fail(err);
        RDebug::Printf("melonDS microphone %d Hz channels=%d", format.rate, format.channels);
        block.store(0);
        rate.store(format.rate);
        Record();
    }
    void BufferToBeEmptied(CMMFBuffer* buffer) override {
        const TDesC8& bytes = static_cast<CMMFDataBuffer*>(buffer)->Data();
        const auto* in = reinterpret_cast<const std::int16_t*>(bytes.Ptr());
        const unsigned frames = bytes.Length() / 2 / format.channels;
        const unsigned pos = head.load(std::memory_order_relaxed);
        const unsigned room = Capacity - (pos - tail.load(std::memory_order_acquire));
        const unsigned n = std::min(frames, room);
        for (unsigned i = 0; i < n; ++i) ring[(pos + i) % Capacity] = in[i * format.channels];
        head.store(pos + n, std::memory_order_release);
        block.store(std::min(frames, Capacity / 4), std::memory_order_relaxed);
        device->RecordData();
    }
    void RecordError(TInt err) override {
        if (err == KErrOverflow || err == KErrUnderflow)
            Record();
        else
            Fail(err);
    }
    void BufferToBeFilled(CMMFBuffer*) override {}
    void PlayError(TInt) override {}
    void ToneFinished(TInt) override {}
    void ConvertError(TInt) override {}
    void DeviceMessage(TUid, const TDesC8&) override {}
};
} // namespace mic

// DevSound has its own active scheduler. Only the main thread calls the DS
// SPU. Release/acquire pairs transfer ownership of whole stereo frames.
struct Audio::Player final : MDevSoundObserver {
    static constexpr unsigned Capacity = Stretch::Capacity;
    static constexpr unsigned Native = 32728; // rate of the DS mixer
    Stretch::Ring ring;
    Stretch stretch;
    std::atomic<unsigned> head{0}, tail{0};
    std::atomic<bool> mute{true}, quit{false};
    RThread thread;
    TRequestStatus done;
    CMMFDevSound* device = nullptr;
    symbian::Pcm16Format format{};
    bool silent = true;
    mic::Recorder recorder;
    int applied = -1;
    // The device keeps several of its buffers queued, so whole ones mean up to
    // half a second between a key and its sound. Playback may not begin before
    // that much was written, so the first ones are full and silent. After that
    // each one carries 20 ms, more if the device ran dry.
    static constexpr unsigned FullBuffers = 8;
    unsigned chunk = 0, filled = 0, submitted = 0, idle = 0;
    std::atomic<unsigned> request{0}, given{0}, played{0}, waiting{0}, ran{0};

    static void RemoteKey(void* ptr, int direction) {
        volume::change(direction, 1);
        static_cast<Player*>(ptr)->Apply();
    }
    void Apply() {
        const int level = volume::Level();
        if (level == applied) return;
        device->SetVolume((device->MaxVolume() * level + volume::Steps / 2) / volume::Steps);
        applied = level;
    }

    static TInt CheckStop(TAny* ptr) {
        auto* p = static_cast<Player*>(ptr);
        if (!p->quit.load()) {
            p->recorder.Check();
            p->Watch();
            return 1;
        }
        CActiveScheduler::Stop();
        return 0;
    }
    // A device that wants only whole buffers stops asking.
    void Watch() {
        if (!chunk || ++idle < 10) return;
        RDebug::Printf("melonDS audio stalled");
        chunk = ~0u;
        ran.fetch_add(1);
        device->Stop();
        Play(KErrNone);
    }
    void RunL() {
        auto* scheduler = new (ELeave) CActiveScheduler;
        CleanupStack::PushL(scheduler);
        CActiveScheduler::Install(scheduler);
        auto* timer = CPeriodic::NewL(CActive::EPriorityStandard);
        CleanupStack::PushL(timer);
        timer->Start(100000, 100000, TCallBack(CheckStop, this));
        device = CMMFDevSound::NewL();
        CleanupStack::PushL(device);
        device->InitializeL(*this, TFourCC(KMMFFourCCCodePCM16), EMMFStatePlaying);
        CBase* keys = nullptr;
        TRAPD(err, keys = symbian::OpenVolumeKeysL(RemoteKey, this));
        if (err) RDebug::Printf("melonDS volume keys unavailable %d", err);
        CActiveScheduler::Start();
        delete keys;
        recorder.Close();
        device->Stop();
        CleanupStack::PopAndDestroy(device);
        CleanupStack::PopAndDestroy(timer);
        CActiveScheduler::Install(nullptr);
        CleanupStack::PopAndDestroy(scheduler);
    }
    static TInt Run(TAny* ptr) {
        auto* p = static_cast<Player*>(ptr);
        auto* cleanup = CTrapCleanup::New();
        if (!cleanup) return KErrNoMemory;
        TRAPD(err, p->RunL());
        if (err) RDebug::Printf("melonDS audio stopped %d", err);
        delete cleanup;
        return err;
    }
    void Play(TInt err) {
        if (err == KErrNone) {
            applied = -1;
            filled = submitted = idle = 0;
            Apply();
            TRAP(err, device->PlayInitL());
        }
        if (err) {
            RDebug::Printf("melonDS audio error %d", err);
            CActiveScheduler::Stop();
        }
    }
    void InitializeComplete(TInt err) override {
        const int rates[] = {48000, 32000, 44100, 22050, 16000};
        if (!err) err = symbian::ConfigurePcm16(device, rates, &format);
        if (!err) RDebug::Printf("melonDS DevSound %d Hz channels=%d", format.rate, format.channels);
        if (!err) chunk = format.rate / 50;
        Play(err);
    }
    void BufferToBeFilled(CMMFBuffer* buffer) override {
        Apply();
        auto out = symbian::RequestPcm16Samples(buffer, format.channels);
        const unsigned room = out.size() / format.channels;
        const bool full = filled < FullBuffers;
        const unsigned count = full ? room : std::min(room, chunk);
        idle = 0;
        filled += full;
        const unsigned end = head.load(std::memory_order_acquire);
        const bool quiet = mute.load(std::memory_order_relaxed);
        if (quiet || silent || full) {
            stretch.Restart(end);
            silent = quiet || full;
        }
        auto *to = out.data();
        const bool stereo = format.channels == 2;
        // The buffer is not in the cache, so it gets whole lines.
        alignas(32) std::int16_t part[64];
        unsigned used = 0;
        stretch.Render(ring, end, count, (Native << 14) / format.rate, [&](int left, int right) {
            if (stereo) {
                part[used++] = left;
                part[used++] = right;
            } else
                part[used++] = (left + right) / 2;
            if (used == std::size(part)) {
                memcpy(to, part, sizeof(part));
                to += used;
                used = 0;
            }
        });
        memcpy(to, part, used * 2);
        tail.store(stretch.Keep(), std::memory_order_release);
        symbian::SubmitPcm16(device, buffer, count * format.channels);
        submitted += count;
        request.store(room * 1000 / format.rate, std::memory_order_relaxed);
        given.store(submitted, std::memory_order_relaxed);
        played.store(device->SamplesPlayed(), std::memory_order_relaxed);
        waiting.store((end - stretch.pos) * 1000 / Native, std::memory_order_relaxed);
    }
    void PlayError(TInt err) override {
        if (err == KErrUnderflow) {
            err = KErrNone;
            ran.fetch_add(1);
            if (chunk < unsigned(format.rate) / 8) chunk += chunk / 2;
        }
        Play(err);
    }
    void ToneFinished(TInt) override {}
    void BufferToBeEmptied(CMMFBuffer*) override {}
    void RecordError(TInt) override {}
    void ConvertError(TInt) override {}
    void DeviceMessage(TUid, const TDesC8&) override {}
};

Audio::Audio() {
    player = new Player;
    _LIT(name, "melonDS-pcm");
    const TInt err = player->thread.Create(name, Player::Run, 0x6000, nullptr, player);
    if (err) {
        RDebug::Printf("melonDS audio thread unavailable %d", err);
        delete player;
        player = nullptr;
        return;
    }
    // It sleeps nearly always, but must not wait for the end of a frame.
    player->thread.SetPriority(EPriorityMuchMore);
    player->thread.Logon(player->done);
    watch::Thread("audio", player->thread.Id(), false);
    player->thread.Resume();
}
Audio::~Audio() {
    if (!player) return;
    player->quit.store(true);
    User::WaitForRequest(player->done);
    player->thread.Close();
    delete player;
}
Audio::Delay Audio::Measure() const {
    if (!player) return {};
    return {player->request.load(std::memory_order_relaxed), player->given.load(std::memory_order_relaxed),
            player->played.load(std::memory_order_relaxed), player->waiting.load(std::memory_order_relaxed), player->ran.load(std::memory_order_relaxed)};
}
void Audio::Mute(bool muted) {
    if (player) player->mute.store(muted, std::memory_order_relaxed);
}
void Audio::Push(const std::int16_t* pcm, int frames) {
    if (!player || player->mute.load(std::memory_order_relaxed)) return;
    const unsigned pos = player->head.load(std::memory_order_relaxed);
    const unsigned used = pos - player->tail.load(std::memory_order_acquire);
    if (used + frames > Player::Capacity) return;
    for (int i = 0; i < frames; i++) {
        auto* dest = player->ring[(pos + i) & (Player::Capacity - 1)];
        dest[0] = *pcm++;
        dest[1] = *pcm++;
    }
    player->head.store(pos + frames, std::memory_order_release);
}
} // namespace belle
