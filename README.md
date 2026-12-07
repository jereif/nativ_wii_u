# Project Nativ — Wii U Port & Optimizations

**English** | [Español](README.es.md)

> [!WARNING]
> **Experimental repository:** both **God of War II (`PCSF00438`)** and **Persona 4 Golden (`PCSE00120`)** are currently **unstable** (expect potential crashes, long stalls during first-time shader compilation, graphical/text glitches, or unimplemented features such as MP4 cutscenes). Use for testing and development purposes only.

> [!NOTE]
> This project, its Wii U port, optimizations, and documentation were developed with **AI assistance (Antigravity / Gemini)** alongside real-hardware testing and debugging.

Port and optimization of [Project Nativ](https://github.com/TheLostPantheon/nativ) (PS Vita ARMv7 → C static recompiler + HLE/GX2 runtime) running natively on **Nintendo Wii U** (real hardware with Aroma).

All optimizations were benchmarked and verified on real console hardware using **God of War II (`PCSF00438`)** as a stress-test target (one of the heaviest and least optimized games in the PS Vita library, emitting up to 850–950 draw calls and 140k+ triangles per frame).

---

## Real Hardware Results (Wii U)

| Scene (*God of War II*) | Baseline | Current | Improvement |
|---|---:|---:|---|
| **Normal gameplay** (~210–455 draws, 60k–86k tris) | ~18–22 fps | **29.1 – 29.9 fps** (33.4–34.4 ms) | **Stable 30 fps** |
| **Heavy combat** (~500–766 draws, 95k–121k tris) | ~12–14 fps | **22.0 – 24.1 fps** (41.6–45.4 ms) | **+8 to +10 fps** |
| **Extreme peak** (~825–900 draws, 140k–150k tris) | 10.2 fps (98 ms) | **15.0 – 19.5 fps** (51.3–66.8 ms) | **-31 to -47 ms/frame** |
| **`graphics` thread (Core 2, ~850 draws)** | 81.7 ms | **28.7 – 31.6 ms** | **~2.6× faster** |
| **`main thread: running commands` (Core 1, ~850 cmds)** | ~13–15 ms | **5.4 – 6.7 ms** | **~2× faster** |
| **Audio (AX 48 kHz)** | ~700 ring resets / 2 min | **0 ring resets** (5,100+ frames) | **Smooth, no stutter** |
| **Stability** | FS / audio hangs | **0 crashes, 0 STRAY/GUARD** | Physics & animations intact |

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

---

## Evaluated Experiments (Optional / Off by Default)

Documented from real-hardware testing to avoid repeating dead ends:
- **1-to-1 PowerPC ASM backend (`--ppc-asm`, `ppc_emit.py`, `ppc_trampoline.S`):** emitted 8,168 functions (~408k insns) and ran 3,600+ frames with 0 crashes, but scored **12.6 fps** vs **16.6–19.5 fps** on GCC `-O2 -flto`. On an in-order CPU like PPC 750, without instruction scheduling, FPR allocation, and cross-function inlining, GCC + LTO beats 1-to-1 ASM.
- **Espresso Paired-Singles in C (`NATIV_WIIU_PS=1`):** ran cleanly on real hardware, but tied / lost ~1 ms because taking `&V.d[k]` forces `VfpRegs` onto the stack and breaks register-to-register FPR usage.
- **`NATIV_GX2_VFETCH=1`:** causes visual glitches on real hardware (needs shader-level debugging); keep `NATIV_GX2_VFETCH=0`.

---

## Real Wii U Hardware Limits (Espresso + Latte)

The Wii U features a **tri-core IBM PowerPC 750CL (Espresso) at 1.24 GHz**, **in-order** execution, no 128-bit SIMD (64-bit Paired-Singles only), and strict cache/pipeline latencies.

1. **Why *God of War II* tops out at ~15–24 fps in heavy combat:**
   - The PS Vita port of *God of War Collection* already ran at ~20–30 fps on Vita itself because it emits **700–950 draw calls**, **120k–150k triangles**, and up to **20,000 dynamic vertices** per frame.
   - At 850–950 draws, **all 3 Espresso cores and the Latte GPU hit their simultaneous limit** (~35–45 ms across Cores 0/1/2 plus ~11–18 ms GPU/present wait).
   - The only remaining high-impact optimization for extreme peaks would be fixing `NATIV_GX2_VFETCH=1` to offload vertex packing (7–13 ms on Core 2) to the GPU.
2. **What to expect in other PS Vita games:**
   - All recompiler, runtime, audio, and GX2 optimizations **carry over automatically to any other title**.
   - Better-optimized Vita games typically emit **150–400 draw calls/frame**. In that range, this baseline already holds a **steady 29–30 fps** with headroom on all 3 cores and clean audio.

---

## Findings in *Persona 4 Golden* (`PCSE00120`)

Tested on real hardware as a second title (16,132 functions, ~1.22M ARM instructions):

- **Performance:** runs at a **locked 28.7 – 30.0 fps** (`33.3–34.9 ms/frame`), with `graphics` taking only **1.9 – 4.9 ms** on Core 2 and ~25 ms idle on Core 0 — confirming well-optimized Vita games have plenty of CPU/GPU headroom on Wii U.
- **32 MB `.text` limit (`abort called` on boot):**
  - Under C (`-O2`/`-Os` + LTO), `.text` reached **38.7 MB**, exceeding PowerPC/CafeOS's ~32 MB code limit.
  - Solved by using `--ppc-asm` (shrinking `.text` to **31.96 MB**, `23.57 MB` RPX) and splitting the shader compiler (`SPIRV-Cross` + `CafeGLSL`) into a separate dynamic library (**`nativ_shaders.rpl`**).
- **RAM pressure (MEM2):** P4G reserves **495 MiB** guest heap + **40 MB** GX2 arena; the largest contiguous free block drops to **4–8 MB**, so `gfx_gx2.c` automatically lowers the vertex/index cache budget from 24 MB down to **5–6 MB**.
- **MP4 cutscenes (`SceMp4`):** without `h_mp4_fail` in `stubs.c`, `SceMp4_05474AF0` returned `0` (success) and the game hung on a black screen waiting for the intro video. Returning an error (`0x80020001`) skips the movie cleanly into gameplay. Hardware H.264 decoding (`h264.rpl` in WUT) + `SceMp4` demuxing remains pending for cutscene playback.
- **Dynamic menu text (`P4`/`P8`/`U8`):** partial texture sampling (`tex_sig`) missed newly rasterized glyphs in the font atlas; `NATIV_GX2_TEX_FULL_PAL=1` was added in `gfx_gx2.c` to hash every byte of paletted/U8 textures.
- **On-the-fly shader compilation:** entering new 3D areas for the first time compiles ~15 shaders back-to-back (~0.3–0.9 s each) until cached in `sd:/nativ/cache/PCSE00120/`.

---

### *Persona 4 Golden* videos

The original `.mp4` files are too heavy for the console. This script converts them to 640x368 without touching the originals (needs `ffmpeg`, or `pip install imageio-ffmpeg`); then copy the new ones over `nativ/PCSE00120/app0/data/movie` on the SD card:

```
python nativ-wiiu/tools/p4g_videos.py
```

## Per-Game Configuration (Packs)

Each game stores **its** Wii U settings in its pack (`nativ/packs/<title>/pack.toml`, or the generated one in `nativ/dump/packs/<title>/pack.toml`), under a `[wiiu]` section:

```toml
[wiiu]
APP = "gow"                                   # .rpx name (wiiu/apps/gow_nativ/gow.rpx)
VARIANT = "abi"                               # generated code folder: recomp_wiiu_abi
RECOMP_FLAGS = "--abi-calls --abi-indirect"   # recompiler flags
BUILD_ENV = "NATIV_LTO=1 NATIV_HOT_O3=game_part5,game_part6"   # build.sh env (comma-separated lists)
RUN_ENV = "RECOMP_CLOCK=fixed"                # runtime env for this game only
```

**Rule:** any fix needed by a new game goes behind a switch (off by default) and is enabled in *that* game's pack, so already-working games keep their tested settings.

- `nativ-wiiu/wiiu_common.txt`: shared settings applied to **all** games on the console.
- `nativ-wiiu/tools/wiiu_game.py <title> show | launch | build | push`: prints settings, generates `launch.txt`, builds the `.rpx`, and uploads it to the console from the pack.
- Each `.rpx` knows its title and reads `sd:/nativ/<title>/launch.txt` and `sd:/nativ/<title>/override.txt` (per-game testing). `sd:/nativ/override.txt` is reserved for console-wide settings (e.g. UDP log IP).

```sh
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py recompile PCSF00438   # uses pack's VARIANT and RECOMP_FLAGS
python nativ-wiiu/tools/wiiu_game.py PCSF00438 build
python nativ-wiiu/tools/wiiu_game.py PCSF00438 push
```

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

### Step 2: Build the Wii U `.rpx` (and `nativ_shaders.rpl`)
Using the pack-driven Python tool (`wiiu_game.py`):
```sh
export DEVKITPRO=/c/devkitPro/opt/devkitpro
python nativ-wiiu/tools/wiiu_game.py PCSF00438 show
python nativ-wiiu/tools/wiiu_game.py PCSF00438 build
```
Or invoking `build.sh` directly:
```sh
export DEVKITPRO=/c/devkitPro/opt/devkitpro
export NATIV_HOT_O3="game_part5 game_part6 mod_libgxm_es4_part0 mod_libgxm_es4_part1"
NATIV_LTO=1 NATIV_LTO_JOBS=8 NATIV_NO_SCALAR_FZ=1 NATIV_FAST_FZF=1 \
  nativ/runtime/platform/wiiu/build.sh nativ/dump/decrypted/<TITLE_ID>/recomp_wiiu_abi nativ-wiiu/build/out.rpx
```

### Step 3: SD Card Layout & Deploy to Wii U
Copy the game assets and `.img` files to the Wii U SD card (`make_sd.ps1` automates the initial copy for `PCSF00438`):
```text
sd:/wiiu/apps/<app>_nativ/<app>.rpx          # e.g. gow_nativ/gow.rpx or p4g_nativ/p4g.rpx
sd:/wiiu/libs/nativ_shaders.rpl              # required when built with shader RPL split
sd:/nativ/override.txt                       # console-wide settings (UDP log IP, etc.)
sd:/nativ/<TITLE_ID>/launch.txt              # entry point, .img modules, RECOMP_FS/APP0
sd:/nativ/<TITLE_ID>/recomp_wiiu/*.img       # game.img, libc.img, libgxm_es4.img, etc.
sd:/nativ/<TITLE_ID>/app0/                   # decrypted game data
```

After the initial SD copy, push updated `.rpx` builds wirelessly over FTP (Aroma FTPiiU):
```powershell
python nativ-wiiu/tools/wiiu_game.py PCSF00438 push --host 192.168.100.10
# Or directly with wiiu_ftp.ps1:
powershell -ExecutionPolicy Bypass -File nativ-wiiu\tools\wiiu_ftp.ps1 -Push -Rpx nativ-wiiu\build\gow_lto.rpx -Host_ 192.168.100.10
```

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
- **Antigravity (Google DeepMind AI):** technical assistance with Core 0/1/2 optimization, GX2, AX audio, PowerPC ASM backend, real-hardware profiling, initial game bring-up, and documentation.

---

## License

This project is licensed under the **GNU General Public License v2.0 (or later)** — see [LICENSE](LICENSE) and [nativ/THIRD_PARTY.md](nativ/THIRD_PARTY.md) for third-party component licenses.
