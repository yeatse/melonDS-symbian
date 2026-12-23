# melonDS for Symbian

A port of melonDS to Symbian^3 phones. The reference device is the Nokia 808
PureView (Belle FP2, ARM11 at 1.3 GHz, VideoCore IV). It runs DS cartridges
at up to full speed with its own touch interface, an ARM recompiler for both
CPUs, and GLES 2.0 renderers for the 2D and 3D engines.

It boots retail games directly in DS mode, with the bundled FreeBIOS and a
generated firmware. DSi mode, wireless play, the GBA slot, homebrew SD access
and savestates in the interface are not supported.

## Quick start

```sh
symbian/build.sh          # from the root of the repository
```

Install `symbian/.symbian/package/melonds.sisx` on the phone, put your `.nds`
files in a folder named `melonds` at the root of any drive, and open melonDS.

## Documentation

- [User guide](docs/user-guide.md): installation, games and covers, controls, saves, what to do when something fails.
- [Architecture](docs/architecture.md): scheduler, recompiler, video, sound, and the rules a change has to respect.
- [Development](docs/development.md): building, running in EKA2L1, tests, replays, measuring, hardware probes.
- [Performance](docs/performance.md): limits of the phone, time budget, current results, lessons.

## Layout

| Path | Contents |
| --- | --- |
| `app/` | Main loop, library, menu, display, input, sound output, files |
| `cpu/` | Recompiler and its runtime, recognized library functions |
| `video/` | GLES renderers for 2D and 3D, shader trial |
| `tests/` | Host tests, replay tools, profile readers |
| `probes/` | Two separate programs that measure the GPU and the CPU of a phone |
| `../src/` | The melonDS core. Changes for the port are plain improvements, or under `MELONDS_NDS_ONLY` (DS only, used by the host tests too) or `__SYMBIAN32__` (needs the phone) |

Keep `src/` compiling without those two macros, as the desktop version of melonDS does.
