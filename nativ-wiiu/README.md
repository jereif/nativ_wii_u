# nativ-wiiu (Esqueleto de port a Wii U)

Estructura base para portar el runtime de **Project Nativ** (PS Vita -> C recompilado) a **Nintendo Wii U (PowerPC Big-Endian)** usando **devkitPPC** y **WUT**.

## Estructura del proyecto

- [CMakeLists.txt](CMakeLists.txt): configuración de compilación para WUT (`wut_create_rpx`).
- [include/rt_wiiu.h](include/rt_wiiu.h):
  - Estructura `Cpu` (registros ARM/VFP).
  - Accesos a memoria guest (`mem_r8/16/32/64`, `mem_w8/16/32/64`) con `__builtin_bswap*` para traducir **Little-Endian (Vita)** ↔ **Big-Endian (PowerPC)**.
  - Traducción de direcciones virtuales de 32 bits por tabla de segmentos (en lugar del bloque plano de 4 GiB de PC).
- [include/vita_subsystems.h](include/vita_subsystems.h): interfaz unificada de subsistemas.
- [src/main.c](src/main.c): bucle principal de Wii U (`WHBProcInit` / `WHBProcIsRunning`).
- [src/mem/vita_mem.c](src/mem/vita_mem.c): tabla de segmentos y asignación de memoria guest sobre la RAM de Wii U.
- [src/kernel/vita_kernel.c](src/kernel/vita_kernel.c): esqueleto HLE (`coreinit`: `OSThread`, `OSMutex`, `OSSemaphore`).
- [src/io/vita_io.c](src/io/vita_io.c): esqueleto de archivos (`app0:/`, `savedata0:/` sobre SD/USB).
- [src/gfx/vita_gx2.c](src/gfx/vita_gx2.c): esqueleto gráfico sobre **GX2** (`WHBGfxInit`, TV + GamePad DRC).
- [src/audio/vita_snd.c](src/audio/vita_snd.c): esqueleto de audio sobre **sndcore2** (`AXInit`).
- [src/input/vita_vpad.c](src/input/vita_vpad.c): esqueleto de controles y táctil sobre **VPAD**.

## Cómo compilar para Wii U (cuando tengas devkitPro / WUT instalado)

```bash
$DEVKITPRO/portlibs/wiiu/bin/powerpc-eabi-cmake -B build
cmake --build build
```

## Estado

Fase 1 (rt.h en PowerPC): hecha. Falta la parte de VFP/NEON en `recomp.py`. Detalles en [docs/fase1.md](docs/fase1.md).
El plan de abajo es el original del esqueleto. El plan que seguimos ahora es portar el runtime de Nativ como plataforma
(`runtime/platform/wiiu/`), no reescribir los subsistemas aquí.

## Próximos pasos técnicos (plan original)

1. **Adaptar `recompiler/rt.h` o `recomp.py`**: emitir llamadas a `mem_r*` / `mem_w*` (Little-Endian) en lugar de punteros directos al bloque de 4 GiB.
2. **Cargador de imagen (`VRIM`)**: leer los `.img` generados por `mkimage.py` en `vita_mem_map_segment` y ejecutar `module_start`.
3. **Kernel HLE mínimo**: mapear `OSCreateThread`, `OSMutex`, `OSSemaphore` y `sceIoOpen`/`Read` para llegar a los primeros logs en consola.
4. **Backend GX2 + Shaders**: traducir `libgxm` a `GX2` y los shaders USSE a Latte/R600.
