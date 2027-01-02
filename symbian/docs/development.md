# Development

## Building

You need a Symbian SDK with the `SymbianApp` and `SymbianGuestServices` modules,
the native E32 publisher and the portable FreeType, PNG, JPEG and zlib
libraries, together with its Python 3.11 environment. The defaults are
`~/symbian-sdk` and `~/.venvs/symbian`; `SYMBIAN_SDK`, `SYMBIAN_CLI` and `PYTHON`
select others. The first build writes `symbian/sdk-location.json`, which stays local.

```sh
symbian/build.sh                  # full build and package
symbian/build.sh --package-only   # incremental
```

The result is `symbian/.symbian/package/melonds.sisx`. The script checks the
UID, the 128 MiB heap and the 512 KiB stack. If a full build stops with
"Compiler dependency graph changed", the old program is still in place: use
`--package-only`.

The SDK compiles every source file below `symbian/`. `CMakeLists.txt` takes
`tests/` and `probes/` out again.

| CMake option | Purpose |
| --- | --- |
| `MELONDS_HOST` | Builds the core and its tests for the computer |
| `MELONDS_DIAGNOSTICS` | Writes logs and tries the shaders at the first start. On by default, off on GitHub; the environment variable of the same name sets the default |
| `MELONDS_BENCH_CHECKPOINT` | Development build with snapshots, frame dumps and frame marks. Off in releases |
| `MELONDS_COARSE_DIVISION` | Makes shader divisions wrong by this many units of 2^-23, vertices and interpolation as coarse as on the phone, and stored bytes wrong in the same way |

Every push builds the package on GitHub (`.github/workflows/symbian.yml`). The
artifact `melonds-<commit>` holds the unsigned package; `melonds-<commit>-elf`
holds the symbols to resolve a crash address. That package has the number
of the run as the last part of its version, writes no logs and does not test the GPU. Use a local build to look for a problem: the first line
of a session in its `log.txt` names the commit it started from, but does not
show uncommitted changes.

## Tests without a game

```sh
cmake -S symbian -B build-host -G Ninja -DMELONDS_HOST=ON
cmake --build build-host && ctest --test-dir build-host --output-on-failure
python3 symbian/tests/recompiler.py --count 5000 --seed 1
python3 symbian/tests/adpcm.py
```

The Python tests need `unicorn` 2.1 and the clang of the SDK. `recompiler.py`
runs random blocks in Unicorn against a reference interpreter: run it with
several seeds after every change of the translator.

`tests/mic/build.py` builds a small DS program that draws the microphone level
and the touch position.

## Running in EKA2L1

`emu.sh` drives a macOS build of EKA2L1 with `--debug-control-port` in a home
folder of its own. It needs a folder that already has an RM-807 firmware.
`MELONDS_LOCAL` (default `~/Developer/melonds-local`) holds that home and all
output; `EKA2L1_HOME`, `EKA2L1_EXE` and `EKA2L1_PORT` override the parts.

```sh
symbian/emu.sh init "$HOME"
symbian/emu.sh rom /path/to/game.nds
symbian/emu.sh host                      # keeps running, use another terminal
symbian/emu.sh install symbian/.symbian/package/melonds.sisx
symbian/emu.sh start
symbian/emu.sh log 30
symbian/emu.sh shot boot
symbian/emu.sh touch 180 536
symbian/emu.sh stop
```

`emu.sh update` replaces the installed program with the last build; close it
first. Restart the emulator after changing EKA2L1 itself. Set
`EKA2L1_MIC_TONE=440` to replace the microphone by a tone.

The emulator proves the logic, not the phone. It accepts every shader, divides
exactly, does not model caches, and its frame rate says nothing about a phone.

### Faults

Translated loads depend on faults that reach the handler of the thread. This
needs SDK 0.3.5 and an EKA2L1 that delivers memory aborts. A line
`melonDS fault` in the log is one that nobody expected, and ends the program.

### Alignment

By default EKA2L1 accepts unaligned transfers that end in KERN-EXEC 3 on an ARM11. Before
a release, start the host with `EKA2L1_ARM_STRICT=1`, play a normal game and a
replay, and expect no `ARMSTRICT` line in the log.

## Replays

`tests/town.txt` plays Pokémon Black (IRBJ, Chinese 2.1.8) from a new game
through the opening, both battles and the first town, 26432 frames. An item is
`frames,hexmask[,x,y]`; a negative mask is pressed for 5 of every 12 frames.

```sh
python3 symbian/tests/trace.py symbian/tests/town.txt town.bin
symbian/emu.sh trace town.bin
symbian/emu.sh start
symbian/emu.sh play       # removes the replay again
```

A replay starts `E:\melonds\game.nds` without the library, with an empty save, a
fixed clock and no sound, and never writes a save. The log ends with the
checksums of memory and screens. Two runs of one build must agree, and so must
a change that only touches drawing or translation. `trace.py` stores no
expected checksum, so `FAIL` there means nothing.

A change of the timing can leave the replay stuck in a dialog. Look at the
pictures, then adjust the waits.

These empty files in `melonds\` select what a replay does:

| File | Effect |
| --- | --- |
| `speed.on` | Runs without a limit and logs the throughput. Not together with `profile.on` |
| `profile.on` | Writes `perf.csv`, in normal play too |
| `armstats.on` | Marks every frame in the log for the tools below (bench build) |
| `frames.on` | Dumps both screens to `frames.rgb` next to `test.bin`. May contain `first,last[,step]` (bench build) |
| `save.on` | Up to 16 frame numbers, separated by commas, that each leave a snapshot `save-N.mln` (bench build) |

A bench build continues from `bench.mln` next to `test.bin`, so that a scene can
be tested alone.

## Checking a change

1. Host tests and `recompiler.py`.
2. Dump the same frames with the old and the new build and compare them:

   ```sh
   python3 symbian/tests/frames.py old.rgb new.rgb
   ```

   It finds small shifts in time and counts new pictures. **A cheaper frame can
   mean that the game now drops pictures, so always look at that count.**
3. After a shader change, compare builds with `MELONDS_COARSE_DIVISION` of -2
   and 2 with the normal one. Set it back to 0.
4. The whole replay, other games, a cold start, and the alignment check.

## Measuring

### On the phone

`log.txt` has a line every two seconds with microseconds per frame, and up to
six `slow` lines for single frames of 25 ms or more. `mix` is the time to submit
the 2D passes, `area` how much of the screens they cover, and `texkb` and `up`
what was uploaded. `memory` appears when the use changes by a megabyte. The `bytes` lines at the start tell which bytes the GPU
stores wrongly when a shader writes them.

After a crash, the last lines are `thread main ended` with the panic, and before
it `fault` with the registers or `allocation failed`. `calls` lists words of the
stack that may be return addresses. Add 0x8000 and look them up in the
`melonds.elf` of the same build; some are left over from earlier calls.

For more, create `melonds\profile.on`, play, return to the library, and copy `perf.csv`:

```sh
python3 symbian/tests/phone.py perf.csv
python3 symbian/tests/phone.py old.csv --compare perf.csv --start 9601 --end 12600
```

- The DS frame rate is `1e6 * sum(n) / sum(wall_us)`. The FPS on the screen also
  counts DS frames, never screen updates.
- `core_us` includes `line_us` (2D, sampled) and `raster_us` (3D). `present_us`
  includes uploads, drawing and the swap. `swap_us` is the wait inside the swap.
- `gl` counts frames of 3D drawn by the GPU, `sw` those drawn by the CPU.
- `gpu_lines` and `cpu_lines` count 2D lines, 384 per frame together. `reads`
  counts pictures read back from the GPU.
- Without `GL_EXT_disjoint_timer_query`, `timer_samples` is 0 and the time of the
  GPU is unknown. Do not derive it from the time spent submitting.

### On the computer

EKA2L1 can count the ARM instructions the phone would execute. Set these before
starting the host, with a new output file each time, and replay a bench build
with `armstats.on` and `profile.on`:

```sh
export EKA2L1_ARM_PROFILE="$PWD/session.arm" EKA2L1_ARM_UID=0xe23d5408
export EKA2L1_ARM_SAMPLE=1 EKA2L1_ARM_MARK='melonDS mark f='
export EKA2L1_ARM_BLOCKS=9601:12600      # optional, for arm_blocks.py
```

`arm_profile.py` prints instructions per frame. It takes the file and a CSV with
the columns `frame,arm9,arm7` of guest instructions, which may be zero.
`arm_blocks.py` attributes the instructions to functions and lines of the ELF of
the same build:

```sh
python3 symbian/tests/arm_blocks.py session.arm symbian/.symbian/build/cmake/melonds.elf run.log \
  --symbolizer llvm-symbolizer --output functions.csv --lines lines.csv
```

Instruction counts alone mislead, because cache misses dominate on the phone.
See [Performance](performance.md).

## Hardware probes

Both are separate programs that write a file in `melonds\`. `build.sh` in
their folder makes the package.

- `probes/gpu` (GPU Probe, `0xE23D5409`, `gpuprobe2.txt`) draws every shader of
  the port with each blend state, alone and piled up. `PROBE_LIMITS=ON` also
  measures the limits of the compiler. A test writes `try`, then `good`,
  `refused` or `broken`; one that never returned is called `hung` at the next start.
- `probes/cpu` (CPU Probe, `0xE23D540A`, `cpuprobe2.txt`) takes half a minute;
  the screen is blue while it works and green at the end. It measures the clock,
  the caches with an idle and a busy GPU, vertices that the GPU transforms, and
  whether a program can go on after an access fault. That needs SDK
  0.3.5; EKA2L1 ends the thread instead.
