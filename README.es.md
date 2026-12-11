# Project Nativ — Wii U Port & Optimizations

[English](README.md) | **Español**

> [!WARNING]
> **Repositorio experimental:** todos los juegos de acá son **experimentales** (puede haber cierres, cuelgues al cargar, pausas largas la primera vez que se compilan los shaders, fallos gráficos o pocos fps). Usalo solo para pruebas y desarrollo.

> [!NOTE]
> Este proyecto, su port a Wii U, optimizaciones y documentación fueron desarrollados con **asistencia de IA (Antigravity / Gemini, y Claude)** junto con pruebas y depuración en hardware real.

Port y optimización de [Project Nativ](https://github.com/TheLostPantheon/nativ) (recompilador estático de PS Vita ARMv7 → C + runtime HLE/GX2) ejecutándose de forma nativa en **Nintendo Wii U** (hardware real con Aroma).

Todas las optimizaciones fueron medidas y verificadas en consola real usando **God of War II (`PCSF00438`)** como caso de prueba de estrés (uno de los juegos más pesados y peor optimizados del catálogo de PS Vita, con hasta 850–950 *draw calls* y 140k+ triángulos por frame).

---

## Estado por juego (consola real, 08/12/2026)

| Juego | Estado | Fps |
|---|---|---|
| **God of War II** (`PCSF00438`) | Jugable | 24–30 fps normal, 16–22 en combates pesados |
| **God of War** (`PCSF00438-gow1`) | Jugable | 17–30 fps |
| **Persona 4 Golden** (`PCSE00120`) | Jugable, lento en 3D | 30 fps en menús, 11–26 fps en 3D |
| **Metal Gear Solid 3** (`PCSE00020`, HD Collection) | Llega al juego, **no es cómodo de jugar** | ~12 fps en la selva |
| **Hotline Miami** (`PCSE00249`) | Jugable (se instala como canal: su código es demasiado grande para un `.rpx` suelto) | 30 fps |
| **Angry Birds Trilogy** (`PCSE00322`) | Jugable en parte (se instala como canal; menús, táctil y niveles andan, faltan algunos pájaros en las jaulas — un error del recompilador, también en PC) | 30 fps |
| **The Walking Dead** (`PCSE00316`) | Jugable (se instala como canal; en las partes pesadas va en cámara lenta, así las decisiones conservan su tiempo) | 14-15 fps |
| **Mortal Kombat** (`PCSE00023`) | **Inestable**, pendiente de arreglar: los personajes desaparecen al atacar, faltan o se ven negras partes del escenario y los efectos de sonido suenan muy agudos | 35–49 fps en las peleas |

De cada juego se probaron solo algunas partes; ninguno se probó de principio a fin.

**Es muy probable que los juegos 3D pesados y los ports no oficiales no lleguen a funcionar en la Wii U.** Metal Gear Solid 3 ya se queda cerca de 12 fps en la selva, así que no se espera que juegos 3D más grandes, como Uncharted, sean jugables. Los ports no oficiales y de fans (por ejemplo el cargador de Android de GTA San Andreas o el port de Unity de Hollow Knight, cuyo código es demasiado grande) no encajan con este recompilador ni con la memoria de la consola. Los mejores candidatos son juegos más livianos, sobre todo 2D o 3D simple.

---

## Optimizaciones Implementadas

### 1. Recompilador ARM→C y Compilación (`nativ/recompiler/recomp.py`, `rt.h`, `build.sh`)
- **Full LTO + `-O3` selectivo:** `NATIV_LTO=1` permite inlining entre archivos `game_part*.c` y elimina tráfico de `Cpu` entre funciones; `NATIV_HOT_O3` compila a `-O3` únicamente las partes más calientes (`game_part5`, `game_part6`, `mod_libgxm_es4_part0/1`) sin exceder el límite de `.text` del RPX (~32 MB).
- **Flotantes y NEON (`NATIV_NO_SCALAR_FZ=1`, `NATIV_FAST_FZF=1`):**
  - Operaciones escalares VFP directas sin llamadas `noinline FZS`.
  - `FZFIN(x)` omite chequeos redundantes de denormales/NaN en operandos e intermedios NEON (conservando el NaN por defecto `0x7fc00000` en el resultado).
  - Escritura directa en `c->vfp.f[]` (`lanes_f`) evitando rebotes FPR→stack→GPR→stack (`F2B`) en PowerPC 750.
- **Convención de llamadas y despacho (`--abi-calls --abi-indirect`):**
  - `RSOC`/`RSIC` aplicado también a `recomp_call_external` (evita guardar/recargar `r4–r11` y `d8–d15` en imports).
  - Recorte de recargas innecesarias (`r12`/`r14`) en `RSIC`.
  - `__builtin_expect(c->stop, 0)` para mantener denso el camino caliente.
- **Inline directo de imports críticos:** `memcpy`, `memmove`, `memset`, `sceClibMemset`, `sceKernelGetProcessTimeWide` y `sceKernelGetProcessTimeLow` se emiten directamente sin pasar por `RSO`/`RSI` ni `recomp_call_external` (eliminando >2,500 llamadas externas por frame).

### 2. Runtime Core 0 y HLE (`platform_wiiu.c`, `display.c`, `main.c`, `kernel.c`, `libc.c`)
- `plat_now_us()` en aritmética de punto fijo (elimina `__udivdi3`, llamado ~21k veces/frame).
- `vclock_idle()` lock-free y sin divisiones.
- `hle_lookup_fast()` con sondeo hash O(1) y `GuestFn` cacheado.
- Funciones puras de `libm` (`sinf`, `cosf`, `tanf`, `atan2f`, `powf`, `expf`, `fmodf`, `sqrtf`, etc.) en `host_preferred()` con implementaciones seguras para Wii U.
- Cache TLS de 8 entradas en `by_work()` (`kernel.c`).

### 3. Prioridades CafeOS y Reparto de Cores (`stubs.c`, `kernel.c`)
En CafeOS un número menor indica mayor prioridad y `NATIV_QUANTUM=0` evita cuelgues del kernel en sesiones largas:
- **`watch_thread`:** prioridad `8` (monitoreo de bloqueos).
- **`audio_out_thread` / `SceGxmDisplayQueue`:** prioridad `11` en **Core 1** (interrumpe al instante a cualquier otro hilo cuando toca mezclar audio).
- **`t5[main]` (lógica del juego):** prioridad `12` exclusivo en **Core 0**.
- **`t13[Render]`:** prioridad `16` en **Core 0+1+2** (corre en Core 1/2 mientras `main` trabaja, y salta a Core 0 solo cuando `main` se bloquea esperando, sin robarle ciclos).
- **`Particle`, `SndStream`, `SceFios*`:** prioridad `18` en **Core 1+2**.

### 4. Audio en Tiempo Real (`display.c`, `audio_wiiu.c`)
- **`NATIV_AUDIO_REALTIME=1` (por defecto en Wii U):** bajo `RECOMP_CLOCK=fixed`, `h_audio_output` y `h_audio_rest` dejan de frenar el audio al reloj fijo de video (`audio_wait_guest`), permitiendo que el hardware AX haga pacing exacto a **48,000 Hz reales** sin importar si el video baja a 15–22 fps.
- Cushion configurable (`NATIV_AUDIO_CUSHION_MS`, por defecto `80 ms`) y limpieza únicamente del hueco en caso de reset en vez de silenciar el ring entero.

### 5. Gráficos GX2 — Core 2 y Core 1 (`gfx_gx2.c`, `gfx_soft.c`, `usse.c`)
- **Core 2 (`graphics`):**
  - `get_shader()` revisa solo `read_idx[]` (`s->nread`) en lugar de dos bucles de 256 entradas por draw (`shaders`: 8.2 ms → 0.3–0.6 ms).
  - `gfx_vertex_pack_range(..., zeroed)` lineal sin `memset` redundante sobre memoria ya limpiada con `dcbz`.
  - Pre-decodificación de `cont_mask`, `lit_c`, `ub_c`, `dep_c` en `UsseProgram` (`usse.c`).
  - Flush unificado con `DCFlushRangeNoSync` (aprovechando la barrera `sync` de `push()`).
  - `NATIV_GX2_WIN_KB=1` reduce el volumen de copias de ventanas LDST manteniendo intactas las animaciones.
- **Core 1 (`main thread` GX2):**
  - Lectura **lock-free** en el consumidor de la cola de comandos (`gx2_backend_step`), eliminando ~900 lock/unlock de mutex por frame.
  - Omisión de `GX2_INVALIDATE_MODE_CPU` redundante en `inv_upto()` y `vnew`/`inew` en consola real (`win_le != 0`, ya que Core 2 ya hizo `DCFlushRange`).
  - Cache de estado para `GX2SetAttribBuffer`, `GX2SetPixelTexture` y `GX2SetPixelSampler` por slot.

### 6. Agregados posteriores (diciembre de 2026)
- **Escala de render (`NATIV_GX2_SCALE=<de>:<a>`):** dibuja la parte 3D de un juego con menos ancho donde frena la GPU.
- **Programas secundarios preparados una sola vez (`usse.c`):** los programitas de preparación que corren en cada dibujo se convierten en una lista de copias en vez de interpretarse cada vez, y se comparan con el intérprete mientras corre. En la vista pesada de MGS3 su costo bajó de 15,2 a 7,8 ms por frame; los fps ahí no cambiaron (pasó a frenar el hilo de render del propio juego). En Persona 4 la mejora es chica. `RECOMP_USSE_PLAN=0` lo apaga.
- **Cachés de vértices e índices:** se descartan las entradas viejas cuando quedan pocos lugares (antes podían trabarse y reempaquetar en cada frame).
- **Callbacks y operaciones atómicas de 64 bits más baratas** (`kernel.c`, `stubs.c`).

---

## Experimentos Evaluados (Opcionales / Desactivados por Defecto)

Para documentar lo probado en hardware real y evitar repetir trabajo:
- **Backend PowerPC ASM 1-a-1 (`--ppc-asm`, `ppc_emit.py`, `ppc_trampoline.S`):** tradujo 8,168 funciones (~408k instrucciones) y corrió 3,600+ frames sin crashes, pero rindió **12.6 fps** frente a **16.6–19.5 fps** de GCC `-O2 -flto`. En un CPU *in-order* como el PPC 750, sin un planificador de instrucciones, asignador de FPRs e inlining entre funciones, GCC + LTO supera ampliamente al ASM 1-a-1.
- **Espresso Paired-Singles en C (`NATIV_WIIU_PS=1`):** funcionó sin errores en hardware real, pero empató / perdió ~1 ms porque tomar `&V.d[k]` fuerza `VfpRegs` a stack y rompe el registro-a-registro en FPRs que GCC logra en C puro.
- **Vértices leídos por la GPU (`NATIV_GX2_VFETCH=1`):** apagado por defecto. Usado en todos los dibujos produce errores gráficos en consola; limitado a las mallas grandes (`NATIV_GX2_VF_MIN`) funciona y está activado en los packs de God of War. En MGS3 no hizo diferencia y queda apagado.

---

## Límites Reales de la Wii U (Espresso + Latte)

La Wii U cuenta con un **IBM PowerPC 750CL tri-core (Espresso) a 1.24 GHz**, arquitectura **in-order**, sin SIMD de 128 bits (solo Paired-Singles de 64 bits) y con latencias estrictas de cache/pipeline.

1. **Por qué *God of War II* toca techo en ~15–24 fps en combate pesado:**
   - El port de PS Vita de *God of War Collection* ya corría a ~20–30 fps en la propia PS Vita porque emite **700–950 draw calls**, **120k–150k triángulos** y hasta **20,000 vértices dinámicos** por frame.
   - Mediciones posteriores (08/12/2026): en los combates lentos el freno es el **hilo principal del propio juego** (la lógica traducida); el hilo gráfico está libre cerca de la mitad del frame.
2. **Qué esperar en otros juegos de PS Vita:**
   - Todas las optimizaciones del recompilador, runtime, audio y GX2 **se heredan automáticamente para cualquier otro título**.
   - Depende del juego. Las escenas livianas (menús, 2D, unos cientos de draws) van a 30 fps; el 3D pesado no (ver MGS3 más abajo). Antes de optimizar un juego conviene mirar qué hilo lo frena.

---

## Notas sobre *Metal Gear Solid 3* (`PCSE00020`)

- **Tamaño del código:** unos 10 MB de código ARM, ~87 MB de `.text` ya traducido. Pasados los 32 MB el programa abortaba al arrancar por dónde ubicaba el enlazador un salto largo; `NATIV_BIG_TEXT=1` en `build.sh` corrige el orden.
- **Solo como canal instalado:** con ese tamaño, un `.rpx` abierto desde la SD falla (error 160-2200), así que se empaqueta como título instalable con `nativ-wiiu/tools/wup/make_title_mgs3.py` y `pack_gow.py`. Hace falta el `otp.bin` de tu propia consola: **nunca lo compartas, lo subas ni lo agregues al repositorio**.
- **La memoria** queda muy justa; el `RUN_ENV` del pack explica cada ajuste.
- **Rendimiento:** en las vistas pesadas de la selva (~2.300 draws por frame) va a ~12 fps; el original apunta a unos 30 en Vita.
- Una vez se colgó al cargar, antes del menú, y no volvió a pasar al abrirlo de nuevo; no se sabe la causa.

---

## Hallazgos en *Persona 4 Golden* (`PCSE00120`)

Probado en hardware real como segundo título (16,132 funciones, ~1.22M instrucciones ARM):

- **Rendimiento:** **30 fps** en menús y escenas livianas; en las zonas 3D, aproximadamente **11–26 fps** según la escena (frenan tanto la CPU como la GPU). Con menos fps los personajes además se mueven más lento. El pack dibuja la parte 3D a 512 píxeles de ancho (`NATIV_GX2_SCALE=840:512`).
- **Límite de 32 MB en `.text` (`abort called` al arrancar):**
  - En C (`-O2`/`-Os` + LTO), el `.text` alcanzó **38.7 MB**, superando el límite de ~32 MB de PowerPC/CafeOS.
  - Se resolvió usando `--ppc-asm` (bajando `.text` a **31.96 MB**, `23.57 MB` en RPX) y separando el compilador de shaders (`SPIRV-Cross` + `CafeGLSL`) a una librería dinámica aparte (**`nativ_shaders.rpl`**).
- **Presión de RAM (MEM2):** P4G reserva **495 MiB** de *guest heap* + **40 MB** de arena GX2; el bloque contiguo libre cae a **4–8 MB**, por lo que `gfx_gx2.c` reduce automáticamente el presupuesto de cachés de vértices/índices de 24 MB a **5–6 MB**.
- **Videos MP4 (`SceMp4`):** se reproducen con los videos convertidos por el script de más abajo.
- **Texto dinámico en menús (`P4`/`P8`/`U8`):** el muestreo parcial de texturas (`tex_sig`) no siempre detectaba glifos nuevos escritos en el atlas de fuente; se agregó `NATIV_GX2_TEX_FULL_PAL=1` en `gfx_gx2.c` para hashear cada byte de texturas paletizadas/U8.
- **Compilación de shaders en tiempo real:** al entrar por primera vez a escenas 3D nuevas, compilar ~15 shaders seguidos toma ~0.3–0.9 s por shader hasta quedar guardados en `sd:/nativ/cache/PCSE00120/`.

---

### Videos de *Persona 4 Golden*

Los `.mp4` originales son demasiado pesados para la consola. Este script los convierte a 640x368 sin tocar los originales (necesita `ffmpeg`, o `pip install imageio-ffmpeg`); después copiá los nuevos sobre `nativ/PCSE00120/app0/data/movie` en la SD:

```
python nativ-wiiu/tools/p4g_videos.py
```

## Configuración por juego (packs)

Cada juego guarda **sus** ajustes de Wii U en su pack (`nativ/packs/<título>/pack.toml`, o el generado en `nativ/dump/packs/<título>/pack.toml`), en una sección `[wiiu]`:

```toml
[wiiu]
APP = "gow"                                   # nombre del .rpx (wiiu/apps/gow_nativ/gow.rpx)
VARIANT = "abi"                               # carpeta del código generado: recomp_wiiu_abi
RECOMP_FLAGS = "--abi-calls --abi-indirect"   # opciones del recompilador
BUILD_ENV = "NATIV_LTO=1 NATIV_HOT_O3=game_part5,game_part6"   # opciones de build.sh (listas con comas)
RUN_ENV = "RECOMP_CLOCK=fixed"                # ajustes del runtime solo para este juego
```

**Regla:** un arreglo que un juego nuevo necesite va detrás de un interruptor (apagado por defecto) y se enciende en el pack de *ese* juego. Así un juego que ya funciona conserva los ajustes con los que se probó.

- `nativ-wiiu/wiiu_common.txt`: lo que llevan **todos** los juegos en la consola.
- `nativ-wiiu/tools/wiiu_game.py <título> show | launch | build | push`: muestra los ajustes, genera el `launch.txt`, compila el `.rpx` y lo sube a la consola, todo desde el pack.
- Cada `.rpx` sabe de qué juego es y lee `sd:/nativ/<título>/launch.txt` y `sd:/nativ/<título>/override.txt` (pruebas de ese juego). `sd:/nativ/override.txt` queda solo para lo de la consola (la IP del log).

```sh
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py recompile PCSF00438   # usa VARIANT y RECOMP_FLAGS del pack
python nativ-wiiu/tools/wiiu_game.py PCSF00438 build
python nativ-wiiu/tools/wiiu_game.py PCSF00438 push
```

## Cómo Usar este Repositorio

### Requisitos Previos
- **Toolchain:** [devkitPro](https://devkitpro.org/) con `devkitPPC` y `wut` (`DEVKITPRO=/c/devkitPro/opt/devkitpro`), más **MSYS2** (`bash`, `xargs`, `make`) en Windows.
- **Python 3:** con `capstone` instalado (`pip install capstone`, o usando `nativ/.venv`).
- **Consola Wii U:** modificada con **Aroma** (y el plugin **FTPiiU** para subir builds por red).
- **Archivos de PS Vita (no incluidos):** dump desencriptado del juego (`eboot.bin` / `sce_module/*.suprx` + datos) y módulos de firmware 3.74 (`libc`, `libgxm_es4`, `libgpu_es4`, `libfios2`) en `nativ/dump/`.
- **Librerías de shaders (solo la primera vez):** compilar `libspirv-cross.a` para PowerPC ejecutando:
  ```sh
  ./nativ-wiiu/tools/build_spirv_cross.sh
  ```

### Paso 1: Importar, Analizar y Recompilar un Juego de Vita
Colocá o importá el título desencriptado en `nativ/dump/decrypted/<TITLE_ID>/` y ejecutá:
```sh
# 1. Convertir SELFs (FAGDec) a ELFs (si aún no son .elf)
python nativ/decrypt/fself2elf.py <carpeta_self> nativ/dump/decrypted/<TITLE_ID>/elf

# 2. Analizar + recompilar + generar imágenes .img para Wii U
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py import <TITLE_ID>
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py analyze <TITLE_ID>
NATIV_TARGET=wiiu python nativ/pipeline/vitarecomp.py recompile <TITLE_ID>
```
*(Los ajustes de cada juego están en la sección `[wiiu]` de `nativ/packs/<TITLE_ID>/pack.toml`.)*

### Paso 2: Compilar el `.rpx` de Wii U (y `nativ_shaders.rpl`)
Usando la herramienta Python basada en packs (`wiiu_game.py`):
```sh
export DEVKITPRO=/c/devkitPro/opt/devkitpro
python nativ-wiiu/tools/wiiu_game.py PCSF00438 show
python nativ-wiiu/tools/wiiu_game.py PCSF00438 build
```
O llamando a `build.sh` directamente:
```sh
export DEVKITPRO=/c/devkitPro/opt/devkitpro
export NATIV_HOT_O3="game_part5 game_part6 mod_libgxm_es4_part0 mod_libgxm_es4_part1"
NATIV_LTO=1 NATIV_LTO_JOBS=8 NATIV_NO_SCALAR_FZ=1 NATIV_FAST_FZF=1 \
  nativ/runtime/platform/wiiu/build.sh nativ/dump/decrypted/<TITLE_ID>/recomp_wiiu_abi nativ-wiiu/build/out.rpx
```

### Paso 3: Estructura en la SD y Subida a la Wii U
Copiá los datos del juego y las imágenes `.img` a la tarjeta SD de la Wii U (`make_sd.ps1` automatiza la copia inicial para `PCSF00438`):
```text
sd:/wiiu/apps/<app>_nativ/<app>.rpx          # ej. gow_nativ/gow.rpx o p4g_nativ/p4g.rpx
sd:/wiiu/libs/nativ_shaders.rpl              # necesario si se compila con shader RPL separado
sd:/nativ/override.txt                       # ajustes globales de consola (IP de log UDP, etc.)
sd:/nativ/<TITLE_ID>/launch.txt              # punto de entrada, módulos .img, RECOMP_FS/APP0
sd:/nativ/<TITLE_ID>/recomp_wiiu/*.img       # game.img, libc.img, libgxm_es4.img, etc.
sd:/nativ/<TITLE_ID>/app0/                   # datos desencriptados del juego
```

Después de la copia inicial a la SD, podés subir los `.rpx` actualizados por Wi-Fi/red vía FTP (Aroma FTPiiU):
```powershell
python nativ-wiiu/tools/wiiu_game.py PCSF00438 push --host 192.168.100.10
# O directamente con wiiu_ftp.ps1:
powershell -ExecutionPolicy Bypass -File nativ-wiiu\tools\wiiu_ftp.ps1 -Push -Rpx nativ-wiiu\build\gow_lto.rpx -Host_ 192.168.100.10
```

> **Botón HOME:** en las pruebas con God of War II, la consola solía colgarse al apretar HOME con el plugin **FTPiiU** activo, y dejó de hacerlo al desactivarlo (probado en una sola sesión; la causa todavía no se conoce). Desactivalo desde el menú de plugins (**L + cruceta abajo + −**) para jugar, y volvé a activarlo cuando quieras subir archivos.

### Paso 4: Logs en Vivo por UDP (Opcional)
Ejecutá el receptor en tu PC (con la misma IP configurada en `NATIV_LOG_UDP` dentro de `override.txt`) antes de abrir el juego en la Wii U:
```sh
python nativ-wiiu/tools/udp_log.py
```
Los logs se guardan automáticamente en `nativ-wiiu/build/log_udp_<MMDD_HHMMSS>.txt`.

---

## Créditos

- **[TheLostPantheon / Project Nativ](https://github.com/TheLostPantheon/nativ):** proyecto base sobre el que se construye todo el recompilador ARMv7, runtime HLE, decodificador de texturas y arquitectura gráfica.
- **[utsnik / mario-wiiu-ports](https://github.com/utsnik/mario-wiiu-ports):** shaders Latte ensamblados y registros GX2 usados en `present_shader.h` (`gx2_shader_pack.h`), además de la referencia de slots de pixel shader en `present_wiiu.c`.
- **[Exzap / CafeGLSL](https://github.com/Exzap/CafeGLSL):** compilador de shaders GLSL → GX2/Latte en consola (`libcafeglsl.a`) usado para compilar en tiempo de ejecución los shaders traducidos.
- **[J-Glitch2502 / 3dii-u](https://github.com/J-Glitch2502/3dii-u):** referencia para alimentar las voces AX (`sndcore2`) mediante ring buffers (`audio_wiiu.c`), patrones de sincronización en WUT (`sync_wiiu.c`) y logging por red.
- **Antigravity (Google DeepMind AI):** asistencia técnica en optimización de Core 0/1/2, GX2, audio AX, backend PowerPC ASM, perfilado en hardware real, soporte inicial y documentación.
- **Claude (Anthropic, mediante Claude Code):** asistencia en nuevas optimizaciones para Wii U, puesta en marcha de God of War 1 y Metal Gear Solid 3, empaquetado y documentación.

---

## Licencia

Este proyecto se distribuye bajo la licencia **GNU General Public License v2.0 (o posterior)** — consultá [LICENSE](LICENSE) y [nativ/THIRD_PARTY.md](nativ/THIRD_PARTY.md) para ver las licencias de componentes de terceros.
