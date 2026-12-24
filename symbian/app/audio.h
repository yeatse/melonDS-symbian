// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace belle {
class Audio {
public:
    Audio();
    ~Audio();
    Audio(const Audio&) = delete;
    Audio& operator=(const Audio&) = delete;
    void Mute(bool muted);
    void Push(const std::int16_t* pcm, int frames);
    // For the log. Milliseconds in one buffer of the device and in ours,
    // frames given to the device and samples it has played (some devices
    // count frames), and how often it had nothing to play.
    struct Delay {
        unsigned request = 0, given = 0, played = 0, waiting = 0, dry = 0;
    };
    Delay Measure() const;

private:
    struct Player;
    Player* player = nullptr;
};

// The volume keys of the phone set the volume of the game in ten steps. They
// come from RemCon on the audio thread, or as plain keys from the window.
namespace volume {
void Set(int level);
int Level();
void Key(int direction); // from the window
int Shown();             // the level for a moment after a key, else -1
} // namespace volume

// The phone plays no sound while it records, and some games sample the
// microphone from start to end. So it opens only while the user holds the camera
// key and a game samples it. It records on the thread of Audio, and only while one exists.
namespace mic {
struct State {
    int rate = 0, error = 0; // of the last attempt
    bool live = false, wanted = false; // records, a game samples it
};
void Allow(bool allowed); // by the user, false while paused
void Want(bool wanted);   // the game reads it
// Always fills the buffer with samples at 47.6 kHz, silence if need be.
int Read(std::int16_t* out, int count);
State Status();
} // namespace mic
} // namespace belle
