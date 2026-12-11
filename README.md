# Project Nativ — Wii U Port & Optimizations

**English** | [Español](README.es.md)

> [!WARNING]
> **Experimental repository:** every game here is **experimental** (expect possible crashes, hangs while loading, long pauses the first time shaders are compiled, graphical glitches or low frame rates). Use for testing and development only.

> [!WARNING]
> **Cemu (Wii U emulator):** the games are quite unstable in Cemu, so **testing them there is not recommended**. Everything is tested and tuned on a real Wii U with Aroma.

> [!NOTE]
> This project, its Wii U port, optimizations, and documentation were developed with **AI assistance (Antigravity / Gemini, and Claude)** alongside real-hardware testing and debugging.

Port and optimization of [Project Nativ](https://github.com/TheLostPantheon/nativ) (PS Vita ARMv7 → C static recompiler + HLE/GX2 runtime) running natively on **Nintendo Wii U** (real hardware with Aroma).

All optimizations were benchmarked and verified on real console hardware using **God of War II (`PCSF00438`)** as a stress-test target (one of the heaviest and least optimized games in the PS Vita library, emitting up to 850–950 draw calls and 140k+ triangles per frame).

---

## Status by game (real hardware, 2026-12-11)

Every game is installed as a **Wii U channel** (WUP) from the console's menu.

| Game | State | Frame rate |
|---|---|---|
| **God of War II** (`PCSF00438`) | Playable (its own channel, with only its own data) | 24–30 fps normal, 16–22 heavy fights |
| **God of War** (`PCSF00438-gow1`) | Playable (its own channel: the collection is split in two) | 17–30 fps |
| **Persona 4 Golden** (`PCSE00120`) | Playable, slow in 3D | 30 fps menus, 11–26 fps in 3D |
| **Metal Gear Solid 3** (`PCSE00020`, HD Collection) | Reaches gameplay, **not comfortable to play** | ~12 fps in the jungle |
| **Hotline Miami** (`PCSE00249`) | Playable | 30 fps |
| **Angry Birds Trilogy** (`PCSE00322`) | Partly playable (menus, touch and levels work, some birds in cages are missing — a recompiler bug, the PC build too) | 30 fps |
| **The Walking Dead** (`PCSE00316`) | Playable (slow parts run in slow motion so choices keep their full time) | 14-15 fps |
| **Mortal Kombat** (`PCSE00023`) | **Unstable**, pending fixes: fighters vanish during attacks, parts of stages missing or black, sound effects too high-pitched | 35–49 fps in fights |

Only parts of each game have been played; none has been tested from start to finish.

**To turn your copy of one of these games** (except Mortal Kombat) into a Wii U channel, use the [converter with a window](#converting-your-games-converter-with-a-window).

**Heavy 3D games and unofficial ports will most likely not work on the Wii U.** Metal Gear Solid 3 already stays near 12 fps in the jungle, so bigger 3D games such as Uncharted are not expected to be playable. Unofficial ports and fan ports (for example the Android loader for GTA San Andreas, or the Unity port of Hollow Knight, whose code is far too large) do not fit this recompiler or the console's memory. The best candidates are lighter games, mostly 2D or simple 3D.

---

## Implemented Optimizations

### 1. ARM→C Recompiler & Build (`nativ/recompiler/recomp.py`, `rt.h`, `build.sh`)
- **Full LTO + selective `-O3`:** `NATIV_LTO=1` enables cross-file inlining across `game_part*.c` and eliminates `Cpu` state traffic across calls; `NATIV_HOT_O3` compiles only the hottest parts (`game_part5`, `game_part6`, `mod_libgxm_es4_part0/1`) at `-O3` without exceeding the ~32 MB RPX `.text` limit.
- **Floats & NEON (`NATIV_NO_SCALAR_FZ=1`, `NATIV_FAST_FZF=1`):**
  - Direct scalar VFP float ops without `noinline FZS` calls.
  - `FZFIN(x)` skips redundant denormal/NaN checks on NEON operands and intermediates (keeping default NaN `0x7fc00000` on outputs).
  - Direct writes to `c->vfp.f[]` (`lanes_f`) avoiding PowerPC 750 FPR→stack→GPR→stack (`F2B`) store-to-load stalls.
- **Calling convention & dispatch (`--abi-calls --abi-indirect`):**
  - `RSOC`/`RSIC` applied to `recomp_call_external` as well (avoids saving/reloading `r4–r11` and `d8–d15` around imports).
  - Trimmed redundant `r12`/`r14` reloads in `RSIC`.
  - `__builtin_expect(c->stop, 0)` to keep the hot path dense.
- **Direct inlining of hot imports:** `memcpy`, `memmove`, `memset`, `sceClibMemset`, `sceKernelGetProcessTimeWide`, and `sceKernelGetProcessTimeLow` are emitted inline without `RSO`/`RSI` or `recomp_call_external` (eliminating >2,500 external calls per frame).

### 2. Core 0 Runtime & HLE (`platform_wiiu.c`, `display.c`, `main.c`, `kernel.c`, `libc.c`)
- Division-free fixed-point `plat_now_us()` (eliminated `__udivdi3`, called ~21k times/frame).
- Lock-free, division-free `vclock_idle()`.
- O(1) hash probe `hle_lookup_fast()` with cached `GuestFn`.
- Pure `libm` functions (`sinf`, `cosf`, `tanf`, `atan2f`, `powf`, `expf`, `fmodf`, `sqrtf`, etc.) routed to `host_preferred()` with Wii U-safe implementations.
- 8-entry TLS cache in `by_work()` (`kernel.c`).

### 3. CafeOS Thread Priorities & Core Affinity (`stubs.c`, `kernel.c`)
In CafeOS, lower numbers mean higher priority, and `NATIV_QUANTUM=0` avoids kernel hangs in long sessions:
- **`watch_thread`:** priority `8` (stall/deadlock watchdog).
- **`audio_out_thread` / `SceGxmDisplayQueue`:** priority `11` on **Core 1** (preempts any other Core 1 thread immediately when mixing audio).
- **`t5[main]` (game logic):** priority `12` exclusive on **Core 0**.
- **`t13[Render]`:** priority `16` on **Core 0+1+2** (runs on Core 1/2 while `main` works, and spills onto Core 0 only while `main` is blocked waiting).
- **`Particle`, `SndStream`, `SceFios*`:** priority `18` on **Core 1+2**.

### 4. Real-Time Audio (`display.c`, `audio_wiiu.c`)
- **`NATIV_AUDIO_REALTIME=1` (default on Wii U):** under `RECOMP_CLOCK=fixed`, `h_audio_output` and `h_audio_rest` no longer throttle audio to the fixed video frame clock (`audio_wait_guest`), letting AX hardware pace at **real 48,000 Hz** even when video drops to 15–22 fps.
- Configurable cushion (`NATIV_AUDIO_CUSHION_MS`, default `80 ms`) and gap-only zeroing on ring reset instead of muting the entire ring.

### 5. GX2 Graphics — Core 2 & Core 1 (`gfx_gx2.c`, `gfx_soft.c`, `usse.c`)
- **Core 2 (`graphics`):**
  - `get_shader()` checks only `read_idx[]` (`s->nread`) instead of two 256-entry loops per draw (`shaders`: 8.2 ms → 0.3–0.6 ms).
  - Linear `gfx_vertex_pack_range(..., zeroed)` skipping redundant `memset` on `dcbz`-zeroed arena memory.
  - Pre-decoded `cont_mask`, `lit_c`, `ub_c`, `dep_c` in `UsseProgram` (`usse.c`).
  - Unified `DCFlushRangeNoSync` (relying on the `sync` barrier in `push()`).
  - `NATIV_GX2_WIN_KB=1` reduces LDST window copy volume while keeping character animations intact.
- **Core 1 (`main thread` GX2):**
  - **Lock-free** consumer fast path in `gx2_backend_step`, eliminating ~900 mutex lock/unlock pairs per frame.
  - Skips redundant `GX2_INVALIDATE_MODE_CPU` in `inv_upto()` and `vnew`/`inew` on real hardware (`win_le != 0`, since Core 2 already ran `DCFlushRange`).
  - Per-slot state caching for `GX2SetAttribBuffer`, `GX2SetPixelTexture`, and `GX2SetPixelSampler`.

### 6. Later additions (December 2026)
- **Render scale (`NATIV_GX2_SCALE=<from>:<to>`):** draws a game's 3D pass at a lower width where the GPU is the limit.
- **Secondary programs prepared once (`usse.c`):** the small per-draw shader setup programs are turned into a list of word moves instead of being interpreted every draw, and checked against the interpreter while running. In MGS3's heavy view their cost went from 15.2 to 7.8 ms a frame; the frame rate there did not change (the game's own render thread became the limit). In Persona 4 the gain is small. `RECOMP_USSE_PLAN=0` turns it off.
- **Vertex/index caches:** old entries are evicted when slots run low (before, they could get stuck and repack every frame).
- **Cheaper callbacks and 64-bit atomics** (`kernel.c`, `stubs.c`).
- **File info cache (`NATIV_IO_STAT_CACHE=1`, `io.c`):** keeps the size and details of read-only files already open, so the system isn't asked on every read. Used by *The Walking Dead*.
- **Fixed clock counting from boot (`RECOMP_CLOCK_IDLE=2`, `display.c`):** like `=1`, but loading time counts too; with `=1` *The Walking Dead* stayed on its start screen.
- **Trophies without a communication ID (`trophy.c`):** when the game passes none, the only folder in `sce_sys/trophy` is used (*Zero Escape* failed with "error installing trophies").
- **Console lock (`console_lock_wiiu.c`):** converter channels start only on the console of their `otp.bin` (see [Converting your games](#converting-your-games-converter-with-a-window)).

---

## Evaluated Experiments (Optional / Off by Default)

Documented from real-hardware testing to avoid repeating dead ends:
- **1-to-1 PowerPC ASM backend (`--ppc-asm`, `ppc_emit.py`, `ppc_trampoline.S`):** emitted 8,168 functions (~408k insns) and ran 3,600+ frames with 0 crashes, but scored **12.6 fps** vs **16.6–19.5 fps** on GCC `-O2 -flto`. On an in-order CPU like PPC 750, without instruction scheduling, FPR allocation, and cross-function inlining, GCC + LTO beats 1-to-1 ASM.
- **Espresso Paired-Singles in C (`NATIV_WIIU_PS=1`):** ran cleanly on real hardware, but tied / lost ~1 ms because taking `&V.d[k]` forces `VfpRegs` onto the stack and breaks register-to-register FPR usage.
- **GPU vertex fetch (`NATIV_GX2_VFETCH=1`):** off by default. Used for every draw it glitches on real hardware; limited to big meshes (`NATIV_GX2_VF_MIN`) it works and is enabled in the God of War packs. In MGS3 it made no real difference and stays off.

---

## Real Wii U Hardware Limits (Espresso + Latte)

The Wii U features a **tri-core IBM PowerPC 750CL (Espresso) at 1.24 GHz**, **in-order** execution, no 128-bit SIMD (64-bit Paired-Singles only), and strict cache/pipeline latencies.

1. **Why *God of War II* tops out at ~15–24 fps in heavy combat:**
   - The PS Vita port of *God of War Collection* already ran at ~20–30 fps on Vita itself because it emits **700–950 draw calls**, **120k–150k triangles**, and up to **20,000 dynamic vertices** per frame.
   - Later measurements (2026-12-08): in the slow fights the limit is the **game's own main thread** (the translated game logic); the graphics thread is idle about half of the frame there.
2. **What to expect in other PS Vita games:**
   - All recompiler, runtime, audio, and GX2 optimizations **carry over automatically to any other title**.
   - It depends on the game. Light scenes (menus, 2D, a few hundred draws) hold 30 fps; heavy 3D does not (see MGS3 below). Check which thread limits a game before optimising it.

---

## Notes on *Metal Gear Solid 3* (`PCSE00020`)

- **Code size:** about 10 MB of ARM code, ~87 MB of `.text` once translated. Over 32 MB the program aborted at start because of where the linker placed a branch trampoline; `NATIV_BIG_TEXT=1` in `build.sh` fixes the order.
- **Channel:** a channel allows far more than the 32 MB of code of a program launched from the SD card (there it failed with error 160-2200).
- **Memory** is very tight; the pack's `RUN_ENV` documents each setting.
- **Performance:** in the heavy jungle views (~2,300 draws a frame) it runs at ~12 fps; the original targets about 30 on Vita.
- One hang while loading, before the menu, was seen once and did not happen on the next start; its cause is unknown.

---

## Findings in *Persona 4 Golden* (`PCSE00120`)

Tested on real hardware as a second title (16,132 functions, ~1.22M ARM instructions):

- **Performance:** **30 fps** in menus and light scenes; in 3D areas roughly **11–26 fps** depending on the scene (both the CPU and the GPU limit). Lower frame rates also make characters move slower. The pack draws the 3D pass 512 pixels wide (`NATIV_GX2_SCALE=840:512`).
- **32 MB `.text` limit (`abort called` on boot):**
  - Under C (`-O2`/`-Os` + LTO), `.text` reached **38.7 MB**, exceeding PowerPC/CafeOS's ~32 MB code limit.
  - Solved by using `--ppc-asm` (shrinking `.text` to **31.96 MB**) and splitting the shader compiler (`SPIRV-Cross` + `CafeGLSL`) into a separate dynamic library (**`nativ_shaders.rpl`**, in `sd:/wiiu/libs/`). As a channel that limit no longer applies, but the pack keeps the setup it was tested with.
- **RAM pressure (MEM2):** P4G reserves **495 MiB** guest heap + **40 MB** GX2 arena; the largest contiguous free block drops to **4–8 MB**, so `gfx_gx2.c` automatically lowers the vertex/index cache budget from 24 MB down to **5–6 MB**.
- **MP4 cutscenes (`SceMp4`):** they play with the videos converted by the script below.
- **Dynamic menu text (`P4`/`P8`/`U8`):** partial texture sampling (`tex_sig`) missed newly rasterized glyphs in the font atlas; `NATIV_GX2_TEX_FULL_PAL=1` was added in `gfx_gx2.c` to hash every byte of paletted/U8 textures.
- **On-the-fly shader compilation:** entering new 3D areas for the first time compiles ~15 shaders back-to-back (~0.3–0.9 s each) until cached in `sd:/nativ/cache/PCSE00120/`.

---

### *Persona 4 Golden* videos

The original `.mp4` files are too heavy for the console. This script converts them to 640x368 without touching the originals (needs `ffmpeg`, or `pip install imageio-ffmpeg`) and puts them in `nativ/dump/decrypted/PCSE00120/movie_wiiu`:

```
python nativ-wiiu/tools/p4g_videos.py
```

## Per-Game Configuration (Packs)

Each game stores **its** Wii U settings in its pack (`nativ/packs/<title>/pack.toml`, or the generated one in `nativ/dump/packs/<title>/pack.toml`), under a `[wiiu]` section:

```toml
[wiiu]
APP = "gow"                                   # the program's name inside the channel
CHANNEL_ID = "000500001047474F"               # the channel's title ID, its menu name and short code
CHANNEL_NAME = "God of War II"
CHANNEL_CODE = "GOW2"
DATA_SKIP = "gow1.self exec/gow1_psp2_"       # (collections) another game's data left out of this channel
CONVERTER = "tested"                          # the converter offers it: tested on the console ("tested: <warning>")
VARIANT = "abi"                               # generated code folder: recomp_wiiu_abi
RECOMP_FLAGS = "--abi-calls --abi-indirect"   # recompiler flags
BUILD_ENV = "NATIV_LTO=1 NATIV_HOT_O3=game_part5,game_part6"   # build.sh env (comma-separated lists)
RUN_ENV = "RECOMP_CLOCK=fixed"                # runtime env for this game only
```

**Rule:** any fix needed by a new game goes behind a switch (off by default) and is enabled in *that* game's pack, so already-working games keep their tested settings.

- `nativ-wiiu/wiiu_common.txt`: shared settings applied to **all** games on the console.
- `nativ-wiiu/tools/wiiu_game.py <title> show | launch | build`: prints settings, generates `launch.txt` and builds the program, all from the pack.
- `DATA_FROM = "<folder>"`: a game in a collection takes its data from the collection's work folder (*God of War*: `PCSF00438`).
- Each channel knows its game. It reads its `launch.txt` from its own content, plus `sd:/nativ/<title>/override.txt` (per-game testing). `sd:/nativ/override.txt` is reserved for console-wide settings (e.g. UDP log IP). Saves, the log and the shader cache stay on the SD card.

```sh
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py recompile PCSF00438   # uses pack's VARIANT and RECOMP_FLAGS
python nativ-wiiu/tools/wiiu_game.py PCSF00438 build
```

## Converting your games (converter with a window)

> [!CAUTION]
> **Every converted channel is unique to your console and cannot be shared.** It is tied to the `otp.bin` it was made with: on any other Wii U it does not start and shows *"This channel was made for another console"*. Each person has to convert their own copy of the game with their own console's `otp.bin`.

To play without doing every step by hand: the converter builds a **Wii U channel** (WUP) from **your own copy** of a Vita game. It only converts games already tested on the console, each with its pack's settings; for any other it says it can't be converted yet.

**What you need:**
- Your copy of the game: the `ux0:app/<TITLE_ID>` folder from your Vita (with its licence; if it lacks one, the `work.bin` or `.rif` separately).
- The Vita firmware: Sony's update file, `PSVUPDAT.PUP` (or `PSP2UPDAT.PUP`; 3.74 was used). It is decrypted only once.
- **Your** Wii U's `otp.bin`: dump it with [Dumpling](https://github.com/emiyl/dumpling) ("Dump files to use Cemu online"; it ends up in `dumpling/Online Files/otp.bin`).
- On the console: **Aroma** (with its Mocha module, included by default) and **WUP Installer**.
- On the PC (Windows): only **devkitPro** with the `wiiu-dev` package. Its [official installer](https://devkitpro.org/wiki/Getting_Started) doesn't list the Wii U: install it in `C:\devkitPro` keeping **Wii Development** checked (it brings the PowerPC compiler); then open **MSYS2** from the Start menu (devkitPro folder) and run `pacman -S wiiu-dev` (Enter to accept everything). Everything else comes inside the program folder, **`ProjectNativ-WiiU`** (Python with its libraries and the MSYS2 tools the build uses). Put it in a path **without spaces** (for example `C:\ProjectNativ-WiiU`): the build can't take spaces. You need plenty of free space: the decrypted game, the build and the channel take several times the game's size.
- From the repository, without that folder: the same as in [Prerequisites](#prerequisites), plus `pip install -r nativ-wiiu/tools/convert_requirements.txt` in `nativ/.venv`. `python nativ-wiiu/tools/make_release.py` builds the program folder (in `nativ-wiiu/build/release/`).

**How to use it:** open `Project Nativ - Wii U.bat` (double-click) in the program folder. From the repository: `nativ\.venv\Scripts\pythonw.exe nativ-wiiu\tools\convert_gui.py`. The first time, a notice appears (the games are unstable and every channel works only on your console): **Accept** opens the converter, **Decline** closes it. The button at the top switches between Spanish and English.

1. Pick the game folder, the `otp.bin`, the firmware and where to put the channel.
2. The window shows which game it is and its warnings. A collection makes one channel per game (*God of War Collection*: two).
3. **Convertir**: the bar shows each step (decrypt, import, analyze, recompile, build for Wii U, assemble and pack the channel). The build can take 30 minutes or more; finished steps are kept.
4. Copy the channel folder to `sd:/install/` and install it with WUP Installer.

Without the window: `python nativ-wiiu/tools/convert.py --list` lists the convertible games, and `convert.py --game <folder> --otp <otp.bin> [--firmware <PUP>] [--lang es|en]` does the same. Its log is `<output>/convert.log`.

> [!IMPORTANT]
> **Disable the FTPiiU plugin before playing.** With FTPiiU active the console may freeze when pressing HOME. Disable it from Aroma's plugin menu (**L + D-pad Down + −**) and turn it back on only when you want to transfer files over the network.

**PS Vita touch screen and rear panel:** the Vita's touch screen is the GamePad's (one finger). For the **rear panel** use **ZL + right stick + ZR**: hold **ZL**, move the cursor with the **right stick** and press **ZR** to touch there. While ZL is held, ZL, ZR and the right stick don't reach the game (the left stick and the buttons do).

**Changing the game's language:** the game asks the "console" which language it is set to, and Nativ answers English. For another language, create the file `sd:/nativ/<TITLE_ID>/override.txt` on the SD card (for example `sd:/nativ/PCSF00438/override.txt` for *God of War II*; *God of War* uses `sd:/nativ/PCSF00438-gow1/override.txt`) with this line:
```text
RECOMP_GAME_LANGUAGE=spanish
```
Values: `spanish`, `english_us`, `english_gb`, `french`, `german`, `italian`, `portuguese_br`, `portuguese_pt`, `japanese`, `dutch`, `russian`, `korean`, `chinese_t`, `chinese_s`, `polish`, `turkish`, `finnish`, `swedish`, `danish`, `norwegian`. No need to convert again: it applies the next time you open the game. To go back to English, delete the line. **The game must include that language**: it depends on your copy's region (for example, the US *Persona 4 Golden*, `PCSE00120`, is English only); if it doesn't, it stays in English or its own default.

**Your files stay yours:**
- The repository holds no games, firmware or built channels, and `.gitignore` blocks `otp.bin`, licences and channel files.
- The `otp.bin` is only used on your PC: it signs the channel and is not copied into it.
- **The channel is tied to your console.** The converter stores a fingerprint of the `otp.bin` in the program (SHA-256; the file can't be recovered from it). On start, the game reads the console's OTP through Mocha and compares: on another console it shows *"This channel was made for another console"* and returns to the menu. If you change consoles, convert again with its `otp.bin` (only the program is rebuilt). Hand builds (`wiiu_game.py`) carry no lock.

---

## How to Use This Repository

### Prerequisites
- **Toolchain:** [devkitPro](https://devkitpro.org/) with `devkitPPC` and `wut` (`DEVKITPRO=/c/devkitPro/opt/devkitpro`), plus **MSYS2** (`bash`, `xargs`, `make`) on Windows.
- **Python 3:** with `capstone` installed (`pip install capstone`, or use `nativ/.venv`).
- **Wii U Console:** modded with **Aroma** (and **FTPiiU** plugin for wireless updates).
- **PS Vita Files (not included):** decrypted game dump (`eboot.bin` / `sce_module/*.suprx` + game assets) and PS Vita 3.74 firmware modules (`libc`, `libgxm_es4`, `libgpu_es4`, `libfios2`) placed under `nativ/dump/`.
- **Third-party shader libs (first time only):** build PowerPC `libspirv-cross.a` once using:
  ```sh
  ./nativ-wiiu/tools/build_spirv_cross.sh
  ```

### Step 1: Import, Analyze, and Recompile a Vita Game
Place or import your decrypted title into `nativ/dump/decrypted/<TITLE_ID>/`, then run:
```sh
# 1. Convert FAGDec SELFs to ELFs (if not already .elf)
python nativ/decrypt/fself2elf.py <input_self_dir> nativ/dump/decrypted/<TITLE_ID>/elf

# 2. Analyze + recompile + generate .img memory images for Wii U
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py import <TITLE_ID>
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py analyze <TITLE_ID>
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py recompile <TITLE_ID>
```
*(Per-game settings are in the `[wiiu]` section of `nativ/packs/<TITLE_ID>/pack.toml`.)*

### Step 2: Build the Wii U program
With the pack-based tool (`wiiu_game.py`):
```sh
export DEVKITPRO=/c/devkitPro/opt/devkitpro
python nativ-wiiu/tools/wiiu_game.py PCSF00438 show
python nativ-wiiu/tools/wiiu_game.py PCSF00438 build
python nativ-wiiu/tools/wiiu_game.py PCSF00438 launch
```

### Step 3: Make and install the channel
`make_title.py` builds the channel folder from the pack (program, `.img` images, game data and `launch.txt`), and `pack_gow.py` packs it as a WUP with your console's `otp.bin`:
```sh
python nativ-wiiu/tools/wup/make_title.py PCSF00438 nativ-wiiu/build/wup/PCSF00438_title
python nativ-wiiu/tools/wup/pack_gow.py <otp.bin> nativ-wiiu/build/wup/PCSF00438_title nativ-wiiu/build/wup/GOW2
```
Copy the `GOW2` folder to `sd:/install/` (or upload it over FTP with Aroma's FTPiiU) and install it with **WUP Installer**. The converter does these same steps on its own. These hand builds carry no console lock. **Never share, commit or upload your `otp.bin`.**

> **HOME button:** in God of War II tests the console often froze on HOME while the **FTPiiU** plugin was active, and stopped doing so with it disabled (tested in a single session; the cause is still unknown). Disable it from the plugin menu (**L + D-pad Down + −**) to play, and enable it again when you want to upload files.

### Step 4: Live UDP Logging (Optional)
Run the listener on your PC (matching `NATIV_LOG_UDP` in `override.txt`) before launching the app on the Wii U:
```sh
python nativ-wiiu/tools/udp_log.py
```
Logs are saved automatically to `nativ-wiiu/build/log_udp_<MMDD_HHMMSS>.txt`.

---

## Credits

- **[TheLostPantheon / Project Nativ](https://github.com/TheLostPantheon/nativ):** upstream base project providing the ARMv7 recompiler, HLE runtime, texture decoder, and graphics architecture.
- **[utsnik / mario-wiiu-ports](https://github.com/utsnik/mario-wiiu-ports):** assembled Latte shaders and GX2 registers used in `present_shader.h` (`gx2_shader_pack.h`), plus the pixel shader input slot reference in `present_wiiu.c`.
- **[Exzap / CafeGLSL](https://github.com/Exzap/CafeGLSL):** on-console GLSL → GX2/Latte shader compiler (`libcafeglsl.a`) used to compile translated shaders at runtime.
- **[J-Glitch2502 / 3dii-u](https://github.com/J-Glitch2502/3dii-u):** reference for feeding Wii U AX (`sndcore2`) ring-buffer voices (`audio_wiiu.c`), WUT synchronization patterns (`sync_wiiu.c`), and network logging.
- **[wiiu-env / libmocha](https://github.com/wiiu-env/libmocha):** reads the console's OTP through Aroma's Mocha, for the console lock of converted channels (LGPL-3.0).
- **Antigravity (Google DeepMind AI):** technical assistance with Core 0/1/2 optimization, GX2, AX audio, PowerPC ASM backend, real-hardware profiling, initial game bring-up, and documentation.
- **Claude (Anthropic, via Claude Code):** assistance with further Wii U optimizations, bring-up of God of War 1, Metal Gear Solid 3, Hotline Miami, Angry Birds Trilogy and The Walking Dead, channels (WUP), the converter with a window, the console lock and documentation.

---

## License

This project is licensed under the **GNU General Public License v2.0 (or later)** — see [LICENSE](LICENSE) and [nativ/THIRD_PARTY.md](nativ/THIRD_PARTY.md) for third-party component licenses.
