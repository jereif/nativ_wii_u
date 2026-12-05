# Fase 2: el runtime de Nativ en Wii U, hasta `module_start`

Estado al 2026-11-29: en curso.

## Herramientas

- `tools/build_rpx.sh <out.rpx> <fuentes.c|.o>... [-- flags]` arma un RPX con devkitPPC y WUT, sin `make`.
- `tools/cemu_run.ps1 -Rpx <rpx> [-Seconds n] [-Until "texto"]` corre el RPX en una copia privada y portable de Cemu
  2.6 (`build/cemu`). Usa un escritorio de Windows propio que nunca se muestra, espera el texto en `log.txt` y muestra
  las líneas de `OSReport` (`logflag` 131076: bit 17 `OSReport`, bit 2 APIs no soportadas).
- `tests/probe`: un RPX que mide lo que el runtime va a necesitar de la consola.

## Lo que midió la prueba en Cemu

| Qué | Resultado |
|---|---|
| Bloque más grande del heap por defecto | 1008 MiB, en `0x10012000` (en la consola real habrá menos) |
| Hilo de coreinit con valor propio (`OSSetThreadSpecific`) | funciona |
| pthreads de WUT, 64 bits bajo un lock | funciona (`0x00030d4000030d40` exacto) |
| Lecturas byte-invertidas (`LE32`) | correctas |
| `__thread` | **no se puede**: `elf2rpl` rechaza las relocaciones `R_PPC_TPREL16_LO/HA` (70, 72). 3dii-u tampoco lo usa |

## Decisiones

### Variables por hilo (sin `__thread`)
- **`rt.h`:** con `RECOMP_NO_TLS`, que se activa solo con `__WIIU__`, `recomp_excl_*` y `recomp_tpidruro` son campos de
  un bloque por hilo que devuelve `recomp_thread_vars()`. La plataforma lo guarda en `OS_THREAD_SPECIFIC_0`. Los nombres
  no cambian, así que el C generado tampoco. Hecho.
- **Runtime:** quedan 14 `__thread` en `core/` (kernel 6, main 7, io 1), más los de otros subsistemas. Plan: una macro
  `RT_THREAD_LOCAL` que en PC sigue siendo `__thread` y en Wii U usa espacios por hilo reservados al primer uso.

### Mapa de memoria
Todo el rango de la Vita que usa el juego tiene que caber en **un solo bloque**, porque `G(a)` es una sola suma:

| Qué | Hoy en PC | En Wii U |
|---|---|---|
| Juego | `0x81000000…` | igual (las direcciones están en el código generado) |
| Módulos de Sony | `0x88000000…0x8bxxxxxx` | igual |
| Variables importadas | `0xfff00000…` (`VAR_BASE`) | `0x80f00000…`, con `analyze.py --var-base`; requiere regenerar para Wii U |
| Heap del runtime | `0x10000000…0x80000000` | después de las imágenes, hasta el final del bloque |

`recomp_mem = bloque - 0x80000000` (la suma da la vuelta en 32 bits). Con 1008 MiB en Cemu, la ventana va de
`0x80000000` a `~0xBF000000`. La Vita real también tiene sus bloques de memoria en `0x8xxxxxxx`.

### Imágenes `.img`
El formato `VRIM` está en little-endian. `load_image` (`main.c`) lee los encabezados como `uint32_t` del host, así que
en Wii U hay que invertirlos. Los datos de los segmentos se copian tal cual, porque la memoria guest es little-endian.

## Resultado (2026-11-29): God of War Collection arranca en Cemu

Con `runtime/platform/wiiu/build.sh` y `tools/cemu_run.ps1`, GoW (PCSF00438) corre en Cemu:

1. Reserva una ventana guest de **816 MiB** (`0x80000000`–`0xB3000000`) y carga las 6 imágenes desde la SD. El heap
   del juego queda en `0x8c100000`–`0xB3000000` (623 MiB).
2. Ejecuta los `module_start` de libc, libgxm, libgpu, libfios2 y steroid: el código recompilado corre en PowerPC.
3. Ejecuta el `module_start` del juego: crea los hilos de FIOS y de trofeos y **monta `gow2_psp2_SCEE.psarc`**
   leyéndolo de la SD.
4. El motor de GoW inicializa sus shaders, la entrada (`ApeInput`) y el hilo de audio, y llega a inicializar NGS. Ahí
   choca con los subsistemas que todavía son stubs (NGS, sceAudioOut, sceCtrl, sceTouch, sceMotion, GXM).

### Cómo se arma

- `NATIV_TARGET=wiiu vitarecomp analyze <title>` y `... recompile <title>` generan `analysis_wiiu/` y `recomp_wiiu/`,
  con las variables importadas en `0x80f00000`. El C cambia respecto del de PC, porque esas direcciones están en el
  código.
- `sh runtime/platform/wiiu/build.sh <dir>/recomp_wiiu <out.rpx>` compila el núcleo del runtime, `platform_wiiu.c`,
  `stubs.c`, zlib y el C del juego, y enlaza el RPX (16 MB para GoW).
- La SD de la copia de Cemu (`build/cemu/portable/sdcard/nativ/`) tiene un junction a la carpeta del juego, para no
  copiar 8 GB, y un `launch.txt` con las variables de entorno y los argumentos que `vitarecomp run` da en PC.
  `recomp_wiiu/fs/app0.link` apunta a `fs:/vol/...`.

### Lo que hubo que cambiar en el runtime

- **Variables por hilo:** `rt_tls.h` (`RT_THREAD_LOCAL`) para las 14 del núcleo; `recomp_thread_vars` para las de `rt.h`.
- **Los 3 núcleos:** cada hilo guest corre en el núcleo de la Wii U que pide su máscara de la Vita
  (`SCE_KERNEL_CPU_MASK_USER_i` → núcleo `i`), o en cualquiera si no pide ninguno. La pila del host es de 2 MiB por
  hilo (`RECOMP_HOST_STACK_KB`).
- **Imágenes:** `load_image` lee los números en little-endian.
- **Endianness:** `kernel.c` (`GetModuleList`/`GetModuleInfo`) leía la memoria guest con casts directos: pasados a
  `RD32`/`WR32`. Con esos casts, el módulo `steroid` se quedaba en un bucle.
- **Diagnóstico:** un watchdog que, si pasan 10 s sin llamadas al sistema, muestra la última llamada de cada hilo y si
  todavía está dentro de ella.

### Problemas conocidos

- ~~Bloqueo intermitente de FIOS~~ **(resuelto el 2026-11-29)**: era una carrera en la emulación de Cemu de
  `OSFastCond_Wait`, que libera su `OSFastMutex` sin el candado de contención que usa `OSFastMutex_Lock`. Un hilo que
  vio el mutex ocupado justo antes de que el que esperaba lo soltara se encolaba después del despertar (que encontró
  la cola vacía) y dormía para siempre con el mutex libre. Lo capturó el watchdog: el hilo principal seguía dentro de
  `WaitLwCond(0x8b0306c0)` y un hilo de FIOS dentro de `UnlockLwMutex(0x8b030698)`, el mutex de esa misma LwCond.
  Arreglo: `runtime/platform/wiiu/sync_wiiu.c` reimplementa los candados y condiciones de newlib (`__syscall_lock_*`,
  `__syscall_cond_*`) sobre `OSMutex`/`OSCondition`, que hacen todo bajo el candado del planificador, y `build.sh` los
  conecta con `ld --wrap`. La espera temporizada usa una alarma periódica (en el plazo y después cada 1 ms), para que
  una señal que llegue antes de dormir no se pierda. Antes se trababa alrededor de 1 de cada 8 corridas; después, 24
  de 24 corridas sin bloqueo.
- `plat_protect` no existe (no hay protección de páginas), así que el seguimiento de escrituras a texturas no funciona.
- Quedan casts directos a memoria guest en los subsistemas que todavía no se compilan para Wii U (gfx, audio, red),
  unos 290 sitios.

## Siguientes pasos (fase 3)

1. **NGS + audio:** `audio/ngs.c` es C portable (mezcla y decodifica en CPU). Falta auditar su endianness y sacar la
   salida por AX (`sndcore2`) en lugar de SDL.
2. **Entrada:** `sceCtrl`/`sceTouch`/`sceMotion` sobre VPAD (GamePad) y KPAD (Pro Controller), con el táctil del
   GamePad como panel frontal.
3. **Pantalla y reloj:** las partes de `display.c` que no son de SDL (vblank, `sceDisplay*`).
4. **Gráficos:** libgxm ya corre como código de Sony; falta el backend GX2 (`gxm_sony.c` → GX2) y los shaders USSE →
   GLSL → CafeGLSL. Es lo más grande.
