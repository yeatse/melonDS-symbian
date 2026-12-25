# Performance

Full speed is 59.83 DS frames per second in every scene, also in games that
draw a new picture only every second frame. State of December 2026.

## Limits of the phone

The Nokia 808 has one ARM11 core at 1.3 GHz, about 16.7 ms or 20M cycles per DS
frame. A 680 MHz phone such as the N8 has half of that. Measured with the CPU
probe:

| | Nokia 808 |
| --- | --- |
| First level, 32 KB of code and 32 KB of data | 3.5 ns |
| Second level, 256 KB, hardly disturbed by the GPU | 15–25 ns |
| Memory | 135–260 ns for data, 115–210 ns for code |
| Address translation beyond 64 pages | 25 ns more |
| Writing a whole line, or a part of one | 35 ns, 280 ns |
| `PLD` | no gain |
| Unaligned `LDR` | works |
| Access fault with a handler, then going on | 3–4 µs |

**Cache misses dominate, mostly those of code.** Leaving translated code is
expensive, whatever the code outside does. Count exits, interrupts and slow
registers, not instructions.

### Limits of the GPU

Measured with the GPU probe. Beyond them, compiling and linking succeed and the
first draw fails or hangs.

| Fragment shader | Limit |
| --- | --- |
| `vec4` alive at once | 9 |
| `vec4` operations | 320 |
| Texture fetches | 30 |
| Array index that is not constant | none |

Vertex shaders have 10 live `vec4` and 13 dynamic uniform reads. For 256×192
pixels a plain texture takes 0.4 ms, a text layer 1.4 ms, a dependent fetch
about 1.3 ms, an upload 2 ms and `glReadPixels` 4.4 ms. A draw costs the CPU
10 µs, or up to 150 µs with changes of state, and the GPU 0.15 to 0.3 ms.
Setting 90 `vec4` uniforms takes 60 to 100 µs. Adding a few KB to a buffer that
the GPU is reading takes less than 0.25 ms. `glGetError` waits for
the GPU, 0.1 ms if it has nothing to do and 30 ms in a game.

One sprite shader hung the GPU without an error although it was within these
limits. The cause is unknown; without fetches inside branches it works.

## Results

### On the 808

Measured before the last round of work on the 2D passes. Rows marked "GPU" are
limited by drawing, not by the CPU. A frame that takes a little too long there
waits for the next refresh of the display, so the rate falls to 30 at once.

| Scene | Frames per second |
| --- | --- |
| Pokémon Black, mean of 11.6 minutes | 58.9 (89% of the time at 58 or more) |
| Town, rooms, menus, opening movie | 60 |
| Flight over the town | 54–60 |
| Title | 54 |
| Gift box | 50–57 |
| Mario Kart DS, race | 58–60 |
| Mario Kart DS, flight over the track | 51–58 |
| Mario Kart DS, choice of driver and kart (GPU) | 29–40 |
| Spirit Tracks, opening (CPU) | 42–45 |
| Phantom Hourglass, opening | 50–55 |
| Mario Kart DS, demo of the title | 44–58 |

### Estimates for the current version

Not yet confirmed on a phone. CPU time in ms per DS frame from a cache
simulation of the whole program with the costs above, without the GL driver.
The lower value gives the program all 256 KB of the second level, the higher
one 64 KB. Layout alone moves them by a few percent between builds.

| Scene | ms | | Scene | ms |
| --- | --- | --- | --- | --- |
| Battle | 4.8–6.8 | | Phantom Hourglass | 5.7–8.2 |
| Town | 5.1–7.6 | | Super Mario 64 DS | 6.2–9.7 |
| Platinum | 3.2–5.0 | | New Super Mario Bros. | 8.2–11.7 |
| Spirit Tracks | 4.8–6.9 | | Mario Kart DS | 8.5–13.1 |
| | | | Mario Kart DS, race | 9.3–14.3 |
| Spirit Tracks, opening | 18.2 (64 KB) | | Mario Kart DS, flight | 6.9 (256 KB) |

## Lessons

- A small table in front of the one for indirect jumps gains nothing, and
  neither does a smaller table: the misses only move.
- **Frames per second on a desktop predict nothing.** Neither do instruction
  counts, once the misses decide.
- **A cheaper frame can be a slower game.** Slices of 2048 cycles looked faster,
  but Phantom Hourglass fell from 30 to 20 pictures per second.
- Work taken over from the guest must be charged in guest time, or movies run ahead.
- The largest gains came from whole library functions, pointless thread
  wake-ups and interrupts whose handlers do nothing.
- Features that the first game never uses (captures, toon shading, fog,
  compressed textures) cost ten times as much until each has a fast path. Try
  other games early.
- A scene whose memory and picture never change is frozen, not cheap.
- Never change a texture or buffer that the GPU still reads. A few small textures
  added to a page in use stopped a menu for half a second.
- A shader must not meet more than four blend states or color masks in a frame.
- Vertices in GL buffers instead of plain memory took the first town from 180 ms
  of drawing per frame to about 3.
