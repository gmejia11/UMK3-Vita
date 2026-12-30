# PS Vita port — build and settings

The Vita build reuses the repository's own build (`umk3-game` plus the tables
extracted from your `.ipa`) and changes only the platform layer and the
packaging. There is no separate CMakeLists.

## Building

Requires [VitaSDK](https://vitasdk.org/) with vitaGL, SDL2 and SDL2_mixer
(`vdpm`), Python 3 and, optionally, Pillow (for the icon and LiveArea).

1. `sudo apt install ninja-build` (or let `build.sh` use Makefiles)
2. `python3 vita/apply_cmake_patch.py` — five insertions in `CMakeLists.txt`
   (already applied in this repository; it is idempotent)
3. `./vita/build.sh path/to/UMK3_1.2.59.ipa [--public]` → `build-vita/umk3.vpk`,
   and `vita/data/` with the game's files, `umk3.pak` and `umk3_tables.bin`
4. Install the VPK with VitaShell, then copy the data to `ux0:data/umk3/`:
   `./vita/deploy_data.sh VITA_IP --all` over VitaShell's FTP (press SELECT in
   VitaShell). Later, `./vita/deploy_data.sh VITA_IP` uploads only `umk3.pak`
   and `umk3_tables.bin` and leaves your saves and `vita.cfg` alone.

With a VPK someone else built, only the data is needed:
`python3 vita/make_data.py path/to/UMK3_1.2.59.ipa` fills `vita/data/`.

## No game data in the VPK

The fight engine's tables (moves, damage, animation tables, the AI's scripts,
the arena names) are not files in the `.ipa`: they live inside the game's
binary, and the PC build compiles them into the program. On the Vita:

- `vita/tables_split.py` turns the three generated files (`logic_tables.c`,
  `level_info.c`, `seq_data.c`) into stubs — the same tables, names and sizes,
  zero-filled — and writes their values and address words to `umk3_tables.bin`.
- `src/vita_tables.c` fills the tables from `ux0:data/umk3/umk3_tables.bin`
  before `main()`, pointing each address word at our own code. A hash of the
  layout must match; if the file is missing or does not match, the Vita shows
  a message and the game quits.
- `--public` uses a generic icon and LiveArea (`make_livearea.py --generic`);
  without it they are made from your `.ipa`'s artwork.

Checked against a build with the tables compiled in: all 1,122 tables come out
byte for byte the same once loaded, every address included.

Files: `vita.cmake` (the backend), `src/vita_plat.c` (all of `platform.h`,
weak symbols), `src/vita_rgl.c` (replaces `rgl_front.c`), `src/vita_fs.c`
(relative paths → `ux0:data/umk3/`, the asset index and `umk3.pak`),
`src/vita_log.c` / `vita_prof.c` (log and profiler).

## Settings: `ux0:data/umk3/vita.cfg`

One `key=value` per line; anything missing takes its default.

| Key | Default | What it does |
|---|---|---|
| `clock` | 1 | CPU 444, bus 222, GPU 222, xbar 166 MHz (an app starts at CPU 333). 0 keeps the system's clocks. |
| `pak` | 1 | Serve `res/` from `umk3.pak`. 0 reads loose files. |
| `facebatch` | 1 | Draw blood drops batched by texture (~15 draw calls instead of thousands). 0 = one call per drop. |
| `facemax` | 0 (200 with `facebatch=0`) | Most drops drawn per frame; 0 = all. |
| `skipdraw` | 1 | When the Vita falls behind, draw only the last of the logic ticks run in a frame. |
| `pvrtc` | 1 | The `.pvr` textures go to the GPU as they are, not decoded: faster loads, less video memory. 0 = decode them on the CPU, as before (try it if a texture looks wrong). |
| `prefetch` | 1 | The files the first load of the menus reads are read during the logos instead, and its PNG pictures decoded, on other cores. What every fight reads, and the files of the two fighters, are then read while in the menus. The lists (`preload.lst`, `fight.lst`) are made by the game, so it helps from the second start on. 0 = off. |
| `musicmem` | 1 | A song is read whole into memory before it plays, so that a slow memory card cannot stop a fight. 0 = read from the card as it plays. |
| `pakcache_mb` | 56 | The most memory to take from what vitaGL leaves unused, to keep files read from `umk3.pak` in it: going back to the menus and later fights read little from the card. 0 = off. |
| `msaa` | 4 | Antialiasing by the GPU: 2 or 4 samples a pixel, 0 = off; smooths the edges of the fighters and stages. Read at start-up. The settings menu's ANTIALIASING does nothing on the Vita. |
| `tex16` | 0 | For what is decoded (the PNGs, with `pvrtc=1`): 1 = opaque textures as RGB565; 2 = also those with alpha as RGBA4444 (half the memory). |
| `kombo_slide` | 1 | 0 = a kombo no longer pushes the opponent away (offline only; also read from `umk3.ini`). 1 is the original game. |
| `chain` | 0 | 1 = no punch-chain limit (99 instead of the arcade's 4–6). Changes gameplay. |
| `sndcache`, `sndcache_mb` | 1, 16 | Keep converted sound effects (up to N MB) instead of converting on every play. |
| `sndfast` | 1 | Fast effect conversion (linear interpolation). |
| `buttons` | — | `5` or `6`: the button layout, over the one saved from OPTIONS → CONTROLS. Without it, the game's own setting is used. |
| `rear` | 1 | Rear touch pad, top half only. 1 = anywhere there is the special button (S). 2 = top-left corner Run, top-right Special. 0 = off. |
| `rearswap` | 0 | With `rear=2`, swaps the two corners. |
| `par` | 0 | 1 = decode PVR textures on 3 cores (`vita_par.c`); nothing to do with `pvrtc=1`. |
| `cores` | 1 | The game's thread alone on core 0; sound, display queue, log, vitaGL's garbage collector and the workers on cores 1-2. 0 = any thread on any of the three, as before. |
| `bloodpar` | 0 | Experiment: 1 = with 256 blood drops or more in a frame, work out their vertices on cores 0-2 (no plugin needed). No gain measured so far. |
| `core4` | 2 | Only with the CapUnlocker plugin (below): what may also run on the 4th CPU core. 1 = the sound mixer. 2 = also the display queue, the log and, with `par=1`, one more texture decoding thread. 0 = off. |
| `circular_pool_mb`, `legacy_pool_mb`, `ram_threshold_mb` | 12, 1, 8 | vitaGL memory pools. Keep `legacy_pool_mb` well under a third of `circular_pool_mb`: vitaGL takes it out of each frame's share. |
| `log` | 1 | Periodic line in `vita_log.txt` every 2 s. The `LOAD` lines are always written. |
| `prof` | 0 | Profiler: draw calls, timings, hitches, `drops:` line. |
| `diag` | 0 | Diagnostics: `missing.txt`, `corrupt.txt`, `ani_bad.txt`, `cursor_bad.txt`, `ani_site.txt`, `sleep_bad.txt`, thread dump with L+R+Select. Writing to the card causes hitches. |
| `quiet` | 0 | 1 = drop everything the game prints. |
| `sgn` | 1 | Treat Vita addresses as positive in the logic's signed comparisons (`umk3_sgn.h`). 0 only for comparison. |
| `anikeep`, `zmalloc` | 0, 0 | Experiments for animation-cursor and uninitialised-memory issues. |

## The 4th CPU core (optional, CapUnlocker)

The Vita gives a game three CPU cores and keeps the fourth for the system. With
[CapUnlocker](https://github.com/GrapheneCt/CapUnlocker) (GrapheneCt) installed,
the port lets background threads use it as well as cores 1-2 (`core4`, above; `src/vita_core4.c`).
The game's own thread, where most of the work is, does not move, so do not
expect a large change in frame rate. Without the plugin they stay on
cores 1-2. Blood (`bloodpar`) uses cores 0-2 only: a frame waits for
it, and the system can hold a thread up on the 4th. **Not run on a Vita yet.**

To install: copy `CapUnlocker.skprx` from its releases to `ur0:tai/`, add
`ur0:tai/CapUnlocker.skprx` under `*KERNEL` in `ur0:tai/config.txt` (keep a copy
of that file first: it is a kernel plugin) and reboot. `vita_log.txt` then says
`core4: audio may use core 3`; `no core 3` means the system refused. If the
sound crackles, try `core4=1`, then `core4=0`.

## The log: `ux0:data/umk3/vita_log.txt`

Opened once and kept open; past 2 MB at start-up it is renamed to
`vita_log_old.txt`. It holds:

- `LOAD fight: N s opens=… from_pack=… in … ms` — one line per load.
- The periodic line: heap, vitaGL's free memory (`vram_free`, `ram_free`,
  `phy_free`), files opened. A crash preceded by those near 0 KB points to
  exhausted graphics pools; that alone does not prove a CPU heap leak.
- `game: frame=… separate us: / corner trap: / kombo push: / death scream:` —
  the game's own notices about the rules that push fighters apart mid-kombo.
- `core4:` — which threads got the 4th core.
- With `prof=1`, `cores:` — how busy each of the four cores was over the last
  two seconds, and the game's, audio, display and log threads' share of a core.
- With `prof=1`: `ticks:`, `times:`, `hitch:`, `slow:`, `who:`, `audio:`,
  `drops: draw_calls=… seen=… drawn=… built=… build_us=…` (`build_us`: time
  spent on the drops' vertices; compare `bloodpar=1` and `0`).

## History

**Faster loads (2026-11-04).** A fight took over 1 min 10 s to load: every
open of a file in `res/` costs ~100 ms on the card (~1900 files in one
folder) and a fight opens hundreds. `make_pak.py` gathers the 5050 read-only
files (333 MB) into `umk3.pak`, read with one `sceIoPread` each; clocks at
the maximum; `vita.cfg` read once. Measured on a Vita: 15.9 s per fight.
Saves, `.mp3` and mods are still read loose; re-run `make_pak.py` after
changing anything in `data/res` (the pack wins over a loose file of the same
name).

**Batched blood, lighter log, kombos (2026-11-14).** Blood drops batched by
texture (`facebatch`), so every drop is drawn again; the log kept open;
diagnostics only with `diag=1`; the rear pad read once per frame; the game's
kombo notices in the log; from MaryNCRT's later releases, KOMBO SLIDE (0.2.0)
and kombos that share a start (0.1.17: holding UP takes the second kombo on
the same button — Mileena's HK, HK, ↑+LK, ↑+HK; also Kabal, Sonya, Stryker and
Kano). Tried on a Vita: the game plays better with the default
`kombo_slide=1`.

**Known: Classic Sub-Zero's arm kombo.** The iOS release's own frame lists
lack the ninjas' `RPCOMBO6`–`RPCOMBO10` for him; the port borrows the four
that exist in Reptile's (the same poses bone for bone) and holds the last pose
for `RPCOMBO10`, which no fighter has.

**Picture shape.** The fight fills the screen (16:9); the menus keep the original 3:2. SETTINGS > VIDEO SETTINGS, ASPECT RATIO: 3:2
gives the original everywhere.

**Hiding the on-screen controls.** SETTINGS > VIDEO SETTINGS, ON-SCREEN CONTROLS: HIDDEN; or `hide_controls=1` in
`ux0:data/umk3/umk3.ini`, where that menu saves its settings. The buttons are not drawn but still answer to touch.

If something looks wrong or runs worse, try `facebatch=0` and open an issue
with `vita_log.txt` from a run with `prof=1`.
