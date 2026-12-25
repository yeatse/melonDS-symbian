# Performance

Full speed is 59.83 DS frames per second in every scene, also in games that
draw a new picture only every second frame.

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

A fetch inside a branch can hang the GPU without an error, also within these limits.

## Results

On the Nokia 808, in frames per second:

| Scene | |
| --- | --- |
| Pokémon Black: town, battles, menus, opening movie | 60 |
| Pokémon Black: title, gift box, flight over the town | 50–60 |
| Mario Kart DS: race | 58–60 |
| Mario Kart DS: demo, flight over the track | 44–58 |
| Phantom Hourglass: opening | 50–55 |
| Spirit Tracks: opening | 42–45 |

The scenes below 60 are limited by the CPU. A 680 MHz phone does not reach full
speed in most games.

## Lessons

- **Frames per second on a desktop predict nothing**, and neither do instruction
  counts, because cache misses decide.
- **A cheaper frame can be a slower game**: it may drop pictures. Count them.
- Work taken over from the guest must be charged in guest time, or movies run ahead.
- The largest gains come from whole library functions, pointless thread wake-ups
  and interrupts whose handlers do nothing.
- Try other games early. Captures, toon shading, fog and compressed textures are
  slow until each has a fast path.
- A scene whose memory and picture never change is frozen, not cheap.
- Never change a texture or buffer that the GPU still reads.
- A shader must not meet more than four blend states or color masks in a frame.
- Keep vertices in GL buffers, never in plain memory.
