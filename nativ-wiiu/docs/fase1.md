# Fase 1: el código recompilado en PowerPC

Estado al 2026-11-29.

## Hecho

`nativ/recompiler/rt.h` compila para Wii U (devkitPPC 16.2, `-mcpu=750 -meabi -mhard-float`) y sigue igual en PC:

- **Orden de bytes.** La memoria del juego queda little-endian, como en la Vita. En un host big-endian, cada
  `RD*`/`WR*`, los atomics y los exclusivos (`LDREX*`/`STREX*`) invierten los bytes con `LE16/LE32/LE64`. GCC los
  convierte en una sola instrucción `lhbrx/lwbrx/sthbrx/stwbrx`. En un host little-endian las macros no hacen nada.
- **Host de 32 bits.** No hay `__int128` (`RSHL_U/RSHL_S` usan la forma exacta sin él) ni atomics de 64 bits, porque
  devkitPPC no trae libatomic:
  - La caché de llamadas indirectas (`RECOMP_LOOKUP_IC`) usa dos palabras, reclamadas con CAS y publicadas con release.
  - `LDREXD/STREXD` llaman a `recomp_atomic64_load` y `recomp_atomic64_cas`, que debe dar el runtime (pendiente).
- **`G(a)`** suma en `uintptr_t`. En 32 bits la suma da la vuelta en 2^32, así que el runtime puede poner `recomp_mem`
  por debajo del bloque que reserva para que el rango de la Vita caiga dentro.

Medido con God of War Collection (PCSF00438): los 32 `.c` generados compilan sin errores y suman **25,9 MB de `.text`**.
Una parte con mucho código (`mod_libc_part0.c`, 6,6 MB de C) da 1,1 MB de código, con 6.798 `lwbrx` y 4.189 `stwbrx`.

Comando de prueba, desde la carpeta `recomp` del juego:

```
powerpc-eabi-gcc -mcpu=750 -meabi -mhard-float -O2 -ffp-contract=off -fno-strict-aliasing -w \
  -I <nativ>/recompiler -I . -c game_part0.c
```

## Fase 1b: VFP/NEON en `recomp.py` (hecha)

El código que emitía `recomp.py` para VFP/NEON suponía un host little-endian. Ya no:

1. **`s[]` sobre `d[]`.** En la Vita `s[2n]` es la mitad baja de `d[n]`, y en la unión de `Cpu.vfp` eso solo se cumple
   en little-endian. Ahora cada índice `s`/`f` de una función terminada pasa por `VS()` (`vs_index`, al final, después
   de `reg_locals`). `VS(i)` es `i` en little-endian y `i ^ 1` en big-endian. Lo mismo vale para los accesos escritos a
   mano en `runtime/core/libc.c` y en los `hooks.c` de los packs.
2. **Carriles NEON.** Los 32 sitios que copiaban bytes entre registros y buffers ahora emiten macros que dicen la
   dirección y el tamaño de elemento:
   - `VG<e>memcpy` / `VP<e>memcpy`: entre registros y un arreglo de elementos nativos;
   - `VPL<e>memcpy` / `VGL<e>memcpy`: entre registros y bytes little-endian de la memoria del juego.

   En little-endian son `memcpy`. En big-endian van elemento por elemento sobre los bits del `uint64_t`. Conservan el
   nombre `memcpy(` y los tres argumentos, así que `_vfp_spans` las sigue leyendo igual.

Comprobado en PC:
- El C de GoW regenerado es **idéntico** al anterior en sus 38 archivos, después de volver los macros a `memcpy` y
  quitar `VS()`.
- Los helpers por valor (`RECOMP_VALUE_LANES`) coinciden con `memcpy` en 20.000 pruebas aleatorias: todas las
  direcciones, tamaños, desplazamientos y longitudes.

Lo que **no** se puede comprobar en PC: que cada sitio use el tamaño de elemento correcto, y `VS()`. En little-endian
cualquier tamaño da el mismo resultado. Hace falta correr código en PowerPC, por ejemplo `dev/insnsweep.py` o el juego
mismo en Cemu o en la consola. Es lo primero que hay que hacer cuando el runtime arranque en la fase 2.

## Después: fase 2

El runtime (`kernel`, `sysmem`, `io`, `libc`) con una plataforma `runtime/platform/wiiu/` en lugar de SDL. Incluye:

- la ventana de memoria: mover el heap de `0x10000000` a justo después de las imágenes, de modo que todo quepa en un
  bloque de la RAM de la Wii U;
- `recomp_atomic64_*`, hilos y TLS;
- los logs por red, que es lo que documenta 3dii-u.

El objetivo es llegar a `module_start` en Cemu.
