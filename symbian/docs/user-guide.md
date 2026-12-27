# User guide

## Installation

1. Put your own `.nds` files in a `melonds` folder at the root of any drive,
   such as `E:\melonds\` or `F:\melonds\` on a memory card. The games of all
   drives appear in one list. File names do not matter.
2. Install `melonds.sisx` on any drive. The package is not signed, so the phone
   has to accept unsigned packages. Its UID is `0xE23D5408`, and it asks for the
   `UserEnvironment` capability because of the microphone and for `SwEvent` to
   use the camera key. Only a phone that also accepts system capabilities in
   unsigned packages installs it.
3. Open melonDS.

The library puts the games you saved last at the top and rescans the folders
when you return to the program. The cross in the upper right corner exits.

### Titles and covers

A file name with Chinese characters is used as the title. Otherwise the title
comes from the banner of the cartridge, in English if there is one, and from
the file name if there is no banner. Chinese text uses the font of the phone;
`melonds\font.ttf` replaces it where that is missing.

For a cover, place an image next to the game with the same name: `Black.png`,
`Black.jpg` or `Black.jpeg` for `Black.nds`. It may have up to 4 MiB, 2048
pixels per side and 2097152 pixels in total. Games without one show the icon
of the cartridge. Nothing is downloaded.

## Playing

In portrait the upper screen fills the width (360×270). The touch screen below
it has 288×216 pixels, with L and R in the margins beside it. The other keys
fill the last 154 rows. In landscape one screen fills the height in the middle
(480×360), the other is a small picture in the top right corner, and the
translucent keys lie over both. The games and the list of them turn with the
phone if the automatic rotation in its settings is on. Orientation in the menu
keeps the games in portrait or in landscape instead. The list always turns.

- In landscape, tap the small screen to swap both. Each game remembers it. The
  touch screen only takes the stylus while it is the large one.
- Where a finger lands decides whether it is the stylus or a key, so a stroke
  that leaves the touch screen does not press anything.
- The middle of the gap between two of A, B, X and Y presses both. The direction
  pad has diagonals, and a thumb that landed on it keeps steering when it slides
  off.
- The call key opens the menu: continue, show the frame rate, set the
  orientation, back to the library. A tap outside the menu continues as well.
- The volume keys set the volume of the game in 10 steps.
- Hold the camera key, halfway is enough, to speak or blow into the microphone. A
  dot above the keys shows that a game listens, in orange while it records. The
  phone plays no sound in that time.

| Phone key | DS |
| --- | --- |
| Direction keys | Direction pad |
| Select key, Enter or 5 | A |
| 1, 2, 3 | B, X, Y |
| 4, 6 | L, R |
| 0 | START |
| \* or # | SELECT |
| Call key, soft keys | Menu |
| Camera key | Microphone |

### Saves

Save inside the game. The save lies next to the game under the game code in
hexadecimal, for example `4a425249.sav` for IRBJ, so move both together. It is
written every 60 frames after a change, when the game pauses, and at exit,
always through a temporary file. Versions of a game with the same code share
one save: make a copy before you switch. A save of the wrong size is refused.

Settings are in `\private\e23d5408\settings.txt` on the drive of the program.

## Problems

The packages from GitHub write no logs. Build one yourself to look for a problem
(see [Development](development.md)). Its logs go to one `melonds` folder: the one on the drive of the program (unless
that is C:), otherwise the first one found from E: on, and C: last.

| File | Contents |
| --- | --- |
| `log.txt` | Commit of the build, GPU driver, benchmarks at the start, then a line every two seconds with the time spent per frame. Older sessions move to `log-old.txt` |
| `gpu.txt` | Which shaders and drawing stages have worked on this phone |
| `badshader.txt` | Source and error of a shader the GPU refused |

The driver of the 808 can accept a shader, fail at its first draw, and hang the
whole phone when more work follows. So such a build draws each new shader once
before the library opens, which takes a few seconds. If one fails, or did not come back the last time, the program
writes `badshader.txt` and ends, at every start until the shader changes or
`gpu.txt` is deleted.

To report a problem, copy `log.txt`, `gpu.txt` and, if present, `badshader.txt`.
