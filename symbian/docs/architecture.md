# Architecture

The DS core, the renderers and the interface share one thread. Only the sound
driver runs in another, fed through a ring buffer. The core is the one of
melonDS with a different scheduler, CPU recompiler and renderer.

Timing is no longer cycle-exact with upstream. Compare pictures, sound and the
progress of a game, never frame checksums against upstream.

## Scheduler (`src/NDS.cpp`)

- Execution is driven by events. Both CPUs run to the next event, or in slices
  of at most 512 cycles while both are awake. Idle loops and HALT jump to the
  next event. While the ARM9 sleeps, the ARM7 runs on and hands over at the
  moment it raises an interrupt for it (`RunSlices`, `ARM9Woken`). Timers the
  ARM7 starts are handled inside its part of the slice.
- The LCD does not schedule every HBlank and line. `GPU::NextNotable` returns
  the next step anybody cares about (VBlank, a line match, HBlank DMA),
  and `GPU::Sync` catches up before an access to video memory, palettes, OAM or
  GPU registers. `GPU::SkipLines` takes lines that look alike in one step.
  **New code that changes the picture must call `Sync` first; new code that
  depends on the time of a line must be known to `NextNotable`.**
- Some games leave the HBlank interrupt on although its handler only walks an
  empty list. `quiet.h` tries the handler on a copy. If it would change
  nothing, the interrupts of the next 32 lines are not delivered, but their
  time is still charged. Without that, animations run ahead. A handler that also
  counts lines in a word it never looks at is skipped as long as the ARM9 sleeps
  in `IntrWait`. `GPU::Wake` brings the word up to date before the ARM9 goes on.

## Recompiler (`cpu/`)

`recompiler.h` translates basic blocks of both CPUs to ARMv6 code, and
`recompiler.cpp` is its runtime. Most guest instructions only get other
register numbers. The interpreter handles what is rare.

- **Loads** have no check. `window.h` keeps the RAM of each CPU at a fixed
  distance from its guest address, so a load is `ldr rd,[r2,address]`. All other
  addresses are reserved but have no memory. A load there faults once:
  `Faulted` replaces it by a branch to code that looks at the page table, and
  uses the `Slow` functions for devices. A word load
  whose alignment is unknown is an `LDM` of one register, which faults as well.
- **A DTCM on top of main RAM** (Super Mario 64) is shown `FarBytes` further on,
  where stack loads go. Its place in main RAM is a hole, so that the ARM7 or
  DMA fault there instead of reading the wrong memory. No system call may
  read main RAM directly, because the kernel does not use the handler.
- **Stores** look up a page table, which also knows protected pages and pages
  with code. Their guards and the exits are shared stubs, and an exit is
  written only when it is first taken.
- **Changed code.** `jit_pages.h` records which 128-byte sections of a page hold
  translated code. A write there by a CPU, DMA or a native store drops only the
  blocks concerned. `jit::generation` grows when the mapping, protection or
  timing changes, which rebuilds the page tables.
- **Math unit.** Division and square root registers are laid out as in the
  device and served by stubs. Results come from a VFP estimate corrected with
  integers (`math_unit.h`), including division by zero, overflow and wide quotients.
- **Geometry commands**, also those written to ports, wait in a buffer until the
  program touches a related register, VBlank comes near or a DMA starts
  (`Queue`, `Drain`, `Ordered`).
- **DMA** halts the ARM9 at the store that starts it. Since blocks go on behind
  branches that are not taken, `Slow::Suspend` leaves the block right there. The
  next instructions may already write to the channel.
- **Mode changes** and returns from interrupts are shared stubs. User mode, FIQ
  and a pending interrupt go to C++.
- **Library functions** of the NitroSDK are recognized by their code
  (`Recognize`) and run natively: waking threads, copying and clearing memory,
  sending display lists (`list_sender.h`), reading the cartridge. Their guest time
  is still charged. A function that does not match exactly is translated as usual.

Aligned block transfers use `LDM`/`STM` on host memory, and the ARM11 faults if
an address is not a multiple of four. Arrays of guest memory therefore need an
explicit `alignas`. EKA2L1 does not notice by default, see
[Development](development.md#alignment).

## Video (`video/`)

### Rules for shaders

The GPU of the phone has hard limits that the compiler does not report. See
[Performance](performance.md#limits-of-the-gpu) for the numbers.

- One shader does one thing. Hardware blending puts the layers together.
- Fetch textures unconditionally and select with arithmetic.
- Division is not exact, so `mod(8.,8.)` can be nearly 8. Never use `/` or
  `mod` on whole numbers: multiply by the exact inverse of a power of two
  (`rem(x,8.,.125)`), or add a margin before `floor`.
- Add 0.0005 to whole numbers over 255 that a shader writes, not more: with
  0.001 the phone stores some bytes one too high (251 becomes 252), which turns
  pale blue pixels of bitmap objects magenta.
- All programs are created by `guard::Link`, which tries them before use. A bad
  shader leaves its evidence and ends the process; there is no fallback.

### 3D

Most display lists come again unchanged in every frame. `GPU3D::SkipList`
recognizes them by a checksum and leaves out those that are out of view. The
pages of an unchanged list are watched like those with translated code
(`jit::Stamp`): without a store to them the list is not read again.
Visible ones become a `GeoMesh`: `meshes.h` keeps their vertices in a GL
buffer, and the GPU transforms and lights them. A frame only notes the matrices
and the light (`GeoState`), of which 16 fit into the uniforms at once. Each
vertex names its place there, so many lists share a draw, and so do the bones
of a figure. The shader puts vertices on whole pixels like the DS, or gaps
show between the parts of a figure.

The geometry engine still takes what a mesh cannot do: lists that change,
translucent polygons and shadows, specular light or more than two lights,
texture coordinates from normals or positions, and lists that cross the far
plane. It takes whole ranges of commands (`GPU3D::Feed`) and transforms
vertices with hand-written assembly. A change of the geometry engine usually
has to be made in `meshVS` as well.

`scene.h` draws both kinds into a 256×192 texture:

- Small textures share an atlas (`atlas.h`), and opaque polygons are sorted by
  state, which leaves 4 to 6 draws per frame. Translucent ones keep their order.
- Vertices and indices go once per frame into one of three GL buffers. From
  plain memory, the driver seems to copy all vertices again at every draw.
- Edge marking, fog and shadows need depth and polygon ID. Only frames that use
  them draw the opaque polygons again into an attribute texture. Shadow
  volumes do not use a stencil.
- Vertices move by 0.4 pixels, so that GL samples where the DS does. The GPU
  cuts them off to 1/16 of a pixel towards the middle of the screen. More than
  0.4375 becomes one half in the left and upper half of the picture, where
  samples then fall on the borders of texels and tiles show seams.
  W-buffer depth becomes `1 - near / w`, which is linear on the screen.
- The DS does not blend a translucent polygon over another one with the same ID.
  `Scene::Group` finds such groups that overlap and lets the depth buffer keep
  them apart, unless something behind the group follows.

The picture differs from the DS in a few pixels and has no antialiasing. The
CPU rasterizer of melonDS still draws frames whose clear plane is a bitmap and
those that do not fit into memory.

### 2D

`compose.cpp` keeps tiles, palettes and OAM in textures, updates them from the
dirty flags of video memory, and collects lines with equal registers into a
batch. `layers.h` has a small shader for each kind of layer, and one with
windows, mosaic and extended palettes. `Mixer::Compose` draws from back to
front. The alpha of the target tells whether a pixel is a second target for
blending, so blending and brightness run in hardware. The driver compiles a
program for each blend state and keeps only a few, so `layers::States` spreads
them over several programs. Layers under an opaque one are left out, and an
unchanged screen is reused. An `Area` (one bit per tile) limits object passes to
what the objects cover. A picture is always composed whole.

Objects are decoded once into pictures of palette indices (`objects.h`), which
stay until their tiles change. The CPU cuts rotated objects to their outline, so
the shader of a pixel is a single fetch. Window masks have two sets, because
games with 3D on both screens change the windows in every other frame.

Memory of layers and objects that are off is not looked at. A game with 3D on
both screens moves the same banks in turn, and would upload everything again in
each frame. `VRAMTaken` tells a set of changes that another one has taken over
the changes of a bank in between, and `VRAMZero_*` the rows that nothing is mapped
to, which need no copy and no compare as long as that lasts.

Films often show a bank of memory directly (`Mixer::Film`). The bank is drawn as
an opaque bitmap layer, and only rows that changed are uploaded. The stores that
decode a film into a bank take a short way through `Slow::Store`, as long as no
line is due.

Sprite mosaic, BG modes 6 and 7, and direct display while captures are on the GPU
are composed line by line on the CPU, as upstream does.

Display capture stays on the GPU in two cases: engine A blended with the bank
it shows (motion trails), and a full-screen capture that the other engine shows
(3D on both screens). The capture stays a texture of colors, and a bitmap layer
or a bitmap of objects that shows the whole bank draws it as a picture. The bank
returns to memory when a CPU, a remapping, another kind of capture or a layer
that reads it in another way needs it (`ReleaseCapture`). Bytes that a shader
packs are not reliable on the phone, so captures never become tiles there.

### Resources in use

If a texture or buffer changes while the GPU still reads it, the driver waits or
copies all of it. Pages of the atlas, the buffer of meshes and the picture of
the keys therefore have two or three copies. A change goes to one that the GPU
is done with, and the others catch up when it is their turn. The keys go up as one
small box for each that changed. The first pages of the atlas are made at the
start, as a new one seems to take the phone about 40 ms.

Games stream the pictures of an animation through the same memory. When a texture
is overwritten, `Texcache` therefore keeps its picture for a while (`Retire`) and
finds it again by the checksums of texels and palette (`Revive`), without decoding
or uploading it.

### Memory

C++ allocations come from mimalloc, whose arenas must be aligned to 32 MiB.
Symbian does not let a program choose the address of a chunk, so an arena of
16 MiB takes 48 MiB of the address budget. `main` therefore reserves one large
arena at the start. If an allocation fails, `new` ends the program without a
message; `watch.cpp` writes the size and the calls to `log.txt`.

## Sound

- The mixer works in blocks of 64 samples. Writing a sound register only mixes
  first when 16 samples are due, so a change can come half a millisecond early.
  ADPCM is decoded in assembly.
- The NitroSDK often plays a buffer that a capture unit is still writing.
  `SPUCaptureUnit::Exchange` lets the channel read what was there before.
- When a game runs too slowly, `app/stretch.h` stretches the sound without
  changing its pitch. **Never tie the pitch to the frame rate.** At full speed it
  only resamples by up to 0.4% against clock drift.
- The driver gets about 20 ms at a time, more after a gap.
- The phone plays nothing while it records, and some games sample the microphone
  all the time, so it opens only while the camera key is held. `Display::Capture`
  takes that key from the system (`SwEvent`) while the program is in front.

## Storage

The first part of a cartridge with both boot programs (16 MiB at most) stays in
memory. The rest is read on demand through 64 blocks of 32 KiB. The core and
the translated code have memory chunks of their own.
