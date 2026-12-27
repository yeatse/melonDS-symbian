// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <vector>
class RFs;

namespace belle {
// Choices from the menu, kept between runs in the private folder.
struct Settings {
    int volume = 2; // of 10
    bool rate = false; // show the frame rate
    int orientation = 0; // of games, see Orientation in display.h
    std::vector<unsigned> swapped; // codes of games with a large lower screen
    void Load(RFs &fs);
    void Save(RFs &fs) const;
    void Sync(RFs &fs); // keep a volume that was changed with the keys
    bool Swapped(unsigned game) const;
    void Swap(RFs &fs, unsigned game);
};
extern Settings settings;
} // namespace belle
