# Fase 3: los subsistemas en Wii U

Estado al 2026-11-29: audio, entrada y presentación hechos; **el backend GX2 dibuja el menú de GoW II en Cemu, con su fondo 3D**.

## Resultado

God of War Collection (PCSF00438) en Cemu:

- **Entra en su bucle principal y presenta frames a ~30 fps** (720×408). Busca la partida guardada, compila los
  shaders del motor y carga el título.
- **Suena:** el motor de sonido del juego (SCREAM 7.4.17) arranca sobre el NGS del runtime y la música
  (`HD1001Q.at9`) se decodifica con LibAtrac9 y sale por AX, a 48 kHz en tiempo real (470 buffers de 512 muestras
  cada 5 s, RMS de 800 a 1900).
- **La imagen es negra:** los draws llegan al backend nulo (`gfx_null.c`).

Para escucharlo, abre la copia privada de Cemu con la ventana visible:

```
build\cemu\Cemu.exe -g build\gow.rpx
```

## Qué se agregó

| Archivo | Qué hace |
|---|---|
| `gfx/display.c` (compilado tal cual) | vblank y reloj del juego, `sceAudioOut`, `sceCtrl`/`sceTouch`/`sceMotion` |
| `audio/ngs.c` + LibAtrac9 (tal cual) | el mezclador NGS y la decodificación ATRAC9/HE-VAG |
| `platform/wiiu/audio_wiiu.c` | los puertos de `sceAudioOut` sobre AX: 2 voces en bucle por puerto, ring con ~50 ms de margen, y la misma espera que en PC (se vuelve cuando queda como mucho el margen más un buffer) |
| `platform/wiiu/input_wiiu.c` | GamePad (VPAD): botones por posición (A círculo, B cruz, X triángulo, Y cuadrado), sticks, y su táctil como panel frontal (1920×1088) |
| `input/motion.c` (tal cual) | sensores de movimiento (todavía sin datos del giroscopio) |
| `gfx/gpu.c`, `gfx/gxm_sony.c` (tal cual) | el driver de GPU que usa libgxm y el observador que convierte su estado en draws |
| `platform/wiiu/gfx_null.c` | el backend de dibujo, vacío por ahora |

**Endianness:** en `rt.h` agregué `RDF`/`WRF` para los floats del juego. Se corrigieron:
- en `ngs.c`, unas 27 lecturas de floats (frecuencias, volúmenes, reverb, EQ, envolventes), la matriz de patches y la
  mezcla maestra, que ahora se guarda en little-endian;
- en `display.c`, la frecuencia de refresco, los registros del sensor de movimiento y el PCM con volumen;
- en `gxm_sony.c`, los atributos de vértice, el viewport y el relleno de color.

En `display.c` hay 6 variables por hilo convertidas a `RT_THREAD_LOCAL`.

**Un fallo que apareció en el camino:** con el driver de GPU todavía en stub, libgxm leía cerca de `0x00159000`
(puntero nulo más un desplazamiento). En PC esa memoria existe y está en cero; en la ventana de Wii U no existe, y
Cemu se caía. Con `gpu.c` portado, eso dejó de pasar.

## Presentación en pantalla (hecha)

`platform/wiiu/present_wiiu.c` muestra el framebuffer que el juego presenta en la TV (1920×1080) y en el GamePad
(854×480). Lo copia a una textura y dibuja un cuadrado con un par de shaders fijos (`present_shader.h`, tomados del port
de Mario para Wii U, MIT), conservando la proporción con barras negras. Se comprobó con una carta de colores
(`NATIV_PRESENT_TEST=1`): los colores y el orden de bytes son correctos.

Copiar con `GX2CopySurface` o `GX2CopyColorBufferToScanBuffer` una superficie lineal escrita por CPU no mostraba nada en
Cemu. Dibujar un cuadrado es lo que hace cualquier juego de Wii U.

`tools/cemu_run.ps1 -ShotAt n -ShotTo archivo.png` toma una captura de la TV con la tecla de Cemu (F12), enviada a sus
ventanas.

## Renderer por software: descartado para jugar

`gfx_dispatch.c` + `gfx_soft.c` + `usse.c` compilan y corren en Wii U, con su endianness auditada (floats, atributos
crudos en los registros USSE, escritura de píxeles, tamaño del GXP), pero no sirven para GoW:

- Con sus sombreadores **sustitutos** (por defecto) descarta todos los draws de GoW (`no position attribute`): solo
  conocen los programas de Shovel Knight. En PC da el mismo framebuffer blanco que en Wii U.
- Con el **intérprete USSE exacto** (`RECOMP_SHADERS=interp`) es demasiado lento: en PC no llega al frame 1500 en más de
  8 minutos.

El renderer de GPU de PC sí muestra el menú en el frame 1500. Por eso **la imagen en Wii U pasa por el backend GX2**.

## Cadena de shaders: prueba de viabilidad (hecha)

Con `RECOMP_GFX_COVERAGE` + `RECOMP_SPIRV_DUMP` en PC se volcaron los **26 pares** de programas (vértice + fragmento)
que GoW usa hasta el menú. Cada uno se pasó por SPIRV-Cross (`build/spirv-cross-pc/spirv-cross.exe --version 450`) y
por el compilador de CafeGLSL para Windows:

- Tal cual: **0 de 26** compilan. Los shaders de vértice leen los vértices con `gl_VertexIndex` de un *storage
  buffer* (SSBO), y la GPU de la Wii U no tiene SSBOs.
- Con cada SSBO cambiado por un *uniform block* de `uvec4` (prueba con un script): **26 de 26** compilan, de 53 a
  119 KB de Latte cada par, en modo `UNIFORM_BLOCK`, sin errores de registros.

O sea: el resto de la traducción USSE → SPIR-V sirve tal cual para la Wii U. Lo único que hay que cambiar es de
dónde sacan los vértices.

## Backend GX2 (primera imagen)

![Menú de GoW II en Cemu](img/gow_menu_wiiu.png)

`runtime/platform/wiiu/gfx_gx2.c` reemplaza en la Wii U al backend de GPU de PC (`gfx_gpu.c`). Dos hilos se reparten el trabajo:

- **El hilo del juego** hace todo lo de CPU: corre los programas secundarios, traduce cada shader (USSE → SPIR-V →
  GLSL con SPIRV-Cross → Latte con CafeGLSL), empaqueta los vértices (el packer de `gfx_soft.c`), arma los uniform
  blocks y decodifica las texturas. Lo deja en memoria de GPU (un anillo de 40 MB) y encola un comando.
- **El hilo principal** (el de GX2) ejecuta la cola: render targets, estado, draws, y presenta cuando el juego hace flip.

Resultado en Cemu: 50 shaders compilados en la consola (0,2–0,4 s cada uno, ninguno falla), unos 30 fps.

**Lo que hizo falta en la cadena de shaders:**

| Problema | Arreglo |
|---|---|
| La GPU de la Wii U no tiene storage buffers | `usse_spirv_set_attrib_input`: los vértices entran como atributos `uvec4` y las ventanas LDST (huesos) como una textura `usampler2D` de 64×64 texeles `uvec4` |
| `"GLSL.std.450"` se empaquetaba con `memcpy`: en big-endian, al revés | Empaquetado byte por byte (`usse_spirv.c`) |
| SPIRV-Cross con `-O2` escribía `umat1x4` en vez de `uvec4` después de unos cuantos shaders | Error del recompilador de CPU de Cemu con un `ble` que usa `cr0` de un bloque anterior: SPIRV-Cross se compila con `-O0` (`tools/build_spirv_cross.sh`) |
| Pila | SPIRV-Cross y CafeGLSL corren en un hilo propio con 16 MB de pila (`NATIV_GX2_STACK_MB`) |

**Profundidad como textura:** GoW lee su depth buffer como textura X8U24 para la niebla. El depth buffer es D24S8
(`0x011`) y, cuando un draw lo muestrea, el hilo principal lo convierte con `GX2ConvertDepthBufferToTextureSurface`.

**El fondo 3D (Kratos y la capa) no se veía** porque Cemu descartaba esos draws. El log de Cemu decía `Unable to compile
shader` para 16 shaders: los únicos que leían las matrices de huesos desde un uniform block con índice calculado, que en
Latte se compila a un VFETCH desde el uniform buffer y el traductor de shaders de Cemu no lo acepta. Se confirmó con
lecturas de huesos en cero (0 errores) y se arregló pasando la ventana LDST a una textura `UINT_R32_G32_B32_A32`, leída
con `texelFetch` (las palabras se guardan en big-endian, como GX2 lee los componentes de 32 bits). En el camino quedaron
`bitfieldInsert/Extract` armados con shifts (Latte no tiene BFE/BFI propios; no era la causa).

Para buscar errores así: el log de Cemu (`build/cemu/portable/log.txt`) y `NATIV_GX2_FLAT` / `NATIV_GX2_VPOS`, que
separan geometría de color. Si ni una posición fija se ve, el draw no se está ejecutando.

**Caché de shaders (hecha):** cada shader compilado se guarda en la SD como `.gsh` (GFD, el formato de los juegos de
Wii U) en `nativ/cache/<título>/`, con nombre según un hash de su SPIR-V. Al arrancar, los 50 shaders del menú se leen
en 24 ms en vez de compilarse en 7,6 s. Se verificó que lo leído es idéntico bit a bit a lo compilado
(`NATIV_GX2_CACHE_VERIFY=1`). `NATIV_GX2_CACHE=0` la apaga; si cambia CafeGLSL, borrar la carpeta.

**Kratos deformado (arreglado a medias).** Con las posiciones del intérprete de la CPU (`NATIV_GX2_VPOS=3`) Kratos sale
igual que en PC, así que los datos de entrada están bien y fallaba el skinning en la GPU. Causa encontrada: la textura de
huesos de 64×64; las filas después de la primera no se leían donde decía el pitch de la superficie, y solo los
huesos de Kratos caían ahí. Con una sola fila (4096×1) **Kratos se ve bien en el frame 1500** (y en una corrida
normal a los 65 s).

**Kratos ya sale bien en Cemu (2026-11-29).** Lo arregló achicar las ventanas LDST: 4 KB por ventana
(`NATIV_GX2_WIN_KB`) y una textura de ventana del ancho justo, en vez de 64 KB por draw. Ahora Kratos sale igual que en PC a
los 26, 45 y 75 s. No está probado cuál de las dos cosas era la que fallaba en Cemu. Lo que sigue quedó como historia de la
búsqueda.

**Rendimiento en la consola** (primer log real, `nativ/log.txt`): ~6 fps. El hilo del juego gastaba 144 ms por frame en
gráficos: empaquetado de vértices 64 ms, copia de ventanas LDST 60 ms (6.9 MB por frame). Se arregló así:
- **Ventanas:** 4 KB como máximo (el juego lee como mucho ~0.75 KB), copia contigua con swap en el lugar, y `DCFlushRange`
  solo de lo escrito.
- **Caché de vértices entre frames:** los draws de 256 vértices o más guardan sus registros empaquetados en un buffer propio.
  La clave es el plan de empaquetado más el rango; una firma de 64 muestras por atributo detecta los cambios, y un buffer
  viejo se libera 6 frames después. Opciones: `NATIV_GX2_VCACHE=0` lo apaga y `NATIV_GX2_VCACHE_MB` fija el presupuesto
  (48 MB por defecto).

En Cemu los gráficos bajan de 30 a 7.9 ms por frame y el juego queda clavado a 30 fps.

**Segundo log de la consola:** 20 fps (49 ms por frame: el juego 15 ms, los gráficos 34 ms). Se agregó:
- **Caché de índices** (los triángulos rebasados y su rango, mismas reglas que la de vértices). Escanear y reconstruir unos
  190.000 índices por frame costaba unos 17 ms.
- **Bloques de uniforms sin copias intermedias.**

En Cemu los gráficos bajan de 7.9 a 5.8 ms. El log ahora se guarda cada 2 s desde el hilo principal, cerrando y reabriendo
el archivo: así sobrevive un apagado. Con HOME se pausa el dibujo mientras la aplicación no está en primer plano (sin probar
en consola).

**Log en la SD** (`NATIV_LOG`, por defecto `nativ/log.txt`; `0` lo apaga): todo stderr, más un informe cada `NATIV_PROF`
frames (300 por defecto) con:
- el hilo del juego por etapa;
- el hilo principal;
- el tiempo de GPU (timestamps `GX2SampleBottomGPUCycle`; en Cemu sale `n/a`);
- los conteos por frame;
- avisos `gx2 note` de lo que el backend no dibuja como pide el juego.

**Fondo negro en la consola real: resuelto (2026-11-29).** Con las teclas de depuración del GamePad (L+R+…, `dbg_keys` en
`gfx_gx2.c`) se vio que las mallas 3D (todas leen la ventana LDST) no salían en la consola. Con los bytes del guest sin swap
(ZL) y las palabras intercambiadas de a pares (ZR una vez) Kratos apareció. La GPU real intercambia los bytes de un texel de
128 bits en bloques de 8 dentro de 64 bits; Cemu lo hace en bloques de 8 dentro de 32.
- **La solución:** `win_copy` arma la ventana según la plataforma. Cemu se detecta por su title ID `ffffffff…`;
  `NATIV_GX2_WIN_LAYOUT=hw|cemu` lo fuerza.
- **Probado y descartado:** texels R32 (8 en 32 en las dos). En Cemu salían vacíos.
- **Ojo:** `build.sh` no recompila lo que depende de un header que cambió (`usse_spirv.h`); hay que tocar los `.c` (`touch`).

Sigue el **parpadeo**. Las teclas L+R+← (cachés de vértices e índices) y L+R+→ (profundidad muestreada) sirven para aislarlo.

Lo que sigue es la historia de la búsqueda:
**Fondo negro en la consola real** (abierto): los draws llegan (traza del frame 900), pero se ven negro con bloques rojo
oscuro. Sospechas:
- el z-clip apagado, que en hardware no recorta los triángulos que cruzan w = 0 (probar `NATIV_GX2_ZCLIP=1`);
- o las ventanas de 64 KB, que ya cambiaron.

**Kratos (historia de la búsqueda).** Corrección de lo anterior: no es otra escena. Los programas "nuevos" del frame 2100 se
dibujan desde el frame 231. Lo que se ve (una columna a la derecha, un puño abajo a la izquierda) es el primer plano de
Kratos mal dibujado. Pasa casi todo el tiempo, no solo pasado el frame 1600. Demostrado:
- **La traducción está bien.** `tools/replay_draw/replay.py` corre en el PC, como C++, el GLSL que recibe CafeGLSL, con los
  datos de un draw volcados en Cemu (`NATIV_GX2_DUMPDRAW=<vprog>:<frame>`, `NATIV_GX2_DUMPDRAW_MIN=<vértices>`). Da las
  mismas posiciones que el intérprete de USSE, vértice por vértice, en draws chicos y grandes de frames malos.
- **Los datos son los del PC.** La matriz de Kratos (`0.889 … -64.812 31.766 15.700`) y la proyección (SA0-14) son idénticas
  a las del PC en el mismo frame (`RECOMP_GPU_TRACE_SYNC` ahora imprime la matriz y las SA). El registro de vértices también.
  Los índices de hueso son 0: cada draw usa una sola matriz, al principio de su ventana, dentro de la ventana
  (`NATIV_GX2_LDSTRANGE=n`).
- **El código Latte parece sano** (`glslcompiler -v`: FLT_TO_INT, MULLO_INT, SETGT_UINT, CNDE_INT, LD; sin lecturas de PV/PS
  vacías).
- **Depende de cómo Cemu rasteriza o recorta.** Con el z-clip de Latte encendido (`NATIV_GX2_ZCLIP=1`) Kratos salió entero a
  los 75 s, pero a los 26 s no, y el texto del menú quedó recortado. Con z llevado a [0, w] en el shader, peor. Cambiar el
  tamaño de la textura de ventana por draw (`NATIV_GX2_WIN_VARY=1`) cambia el dibujo roto.
- **Descartado:**
  - la caché de shaders de Cemu (borrada);
  - el hash de texturas de Cemu (una palabra por texel y sellos: nada);
  - reuso de direcciones de la arena (120 MB: igual);
  - culling (`NATIV_GX2_CULL=1|2`);
  - denormales (`RECOMP_NO_RUNFAST=1` en PC sigue bien);
  - entrada y audio (`NATIV_INPUT_OFF`, `NATIV_AUDIO_OFF`).

Quedó del intento:
- **Contadores de visibilidad.** `vis_addr` se escriben al terminar cada escena (todo cuenta como visible, como hace
  `gfx_soft.c` con los SET). Antes el backend no los escribía nunca.
- **Invalidación de los buffers de cada draw.** Ahora lleva el bit CPU (es lo que avisa a la caché de buffers de Cemu).
- **Sello en el texel 0 de la ventana.** Las ventanas empiezan en la palabra 4.

Siguiente: ver qué hace Cemu con los triángulos que cruzan w = 0 (o probar en una Wii U real). También comparar un draw
roto renderizado en el PC con el mismo recorte que GX2.

**Diagnóstico** (en `launch.txt`): `NATIV_GX2_LOG=1` (cada shader nuevo), `NATIV_GX2_TRACE=a-b[,c-d]` (cada escena y draw de
esos frames), `NATIV_GX2_DUMPDRAW`, `NATIV_GX2_LDSTRANGE=n`, `NATIV_GX2_ZCLIP=1`, `NATIV_GX2_WIN_VARY=1`, `NATIV_GX2_ARENA_MB=n`, `RECOMP_PEEK=addr:n,...@every` (palabras del guest cada n frames, PC y Wii U), `NATIV_GX2_DUMP=<dir>` (SPIR-V y GLSL de cada shader), `NATIV_GX2_DISASM=<addr,...>` (código Latte),
`NATIV_GX2_SKIP=<addr,...>`, `NATIV_GX2_FLAT=<addr,...>` (fragmentos en magenta), `NATIV_GX2_VPOS=1` (posiciones fijas
en los vértices con huesos; `=3` las del intérprete de la CPU, desde `NATIV_GX2_VPOS_FROM`), `NATIV_GX2_FREEZE=n` (la pantalla
se queda en el frame n), `NATIV_GX2_NOKILL=1` (sin `discard`), `NATIV_GX2_NODS=1|2|3`, `NATIV_GX2_CULL=1|2`, `RECOMP_GFX=soft` (el renderer por software), `NATIV_INPUT_LOG=1` (cada cambio del pad), `NATIV_INPUT_OFF=1` (pad quieto), `NATIV_AUDIO_OFF=1` (sin dispositivo de audio).

**Pendiente del backend:** sprites de puntos y líneas, cubemaps, mipmaps (solo nivel 0), targets float/sRGB (todo
RGBA8), lectura de targets por la CPU.

## Siguiente

1. **El primer plano de Kratos sale mal en Cemu** (arriba): la traducción y los datos están bien; mirar el recorte en Cemu o probar en una Wii U real. Probar el juego más allá del menú.
2. **Entrada:** giroscopio del GamePad, Pro Controller (KPAD) y panel trasero.

### 2026-11-30: ventanas LDST como uniform block en la consola
Prueba en consola con `NATIV_GX2_VPOS=3` (posiciones por CPU, sin leer la textura de ventanas): aparece la espada de Kratos en su lugar
(la cara y la capa siguen negras: su color también sale de la ventana). Con todas las cachés de la GPU invalidadas antes de cada draw
(L+R+PLUS modo 3) nada cambia. Conclusión: la GPU real lee mal la textura de ventanas. Nuevo modo `usse_spirv_set_ldst_ubo`: las
ventanas en un uniform block `NWIN` (set 0 binding 1, 4096 uvec4, valores en orden del host), leído con índice calculado. Por defecto en
la consola; Cemu sigue con la textura (no traduce esas lecturas: con `NATIV_GX2_WIN_UBO=1` en Cemu el 3D no se dibuja).
`NATIV_GX2_WIN_UBO=0|1` fuerza uno u otro.
Resultado en consola (2026-11-30): con el uniform block tampoco aparece Kratos y además desaparece la capa. Se agregó una autoprueba al
arrancar (`win_selftest`, `NATIV_GX2_WIN_TEST=0` la apaga): un shader de vértices lee un patrón conocido por textura y por bloque con
las 8 disposiciones de bytes, escribe cada palabra como color de un punto en un target RGBA8 y la CPU lo lee de vuelta. Escribe en el
log cuántas palabras salen bien y se queda con la primera combinación correcta. En Cemu lee todo 0 (Cemu no devuelve a memoria lo que
dibuja la GPU) y queda el modo por defecto.
Resultado de la autoprueba en consola (2026-11-30): textura y bloque leen bien **solo** con los bytes tal como los tiene el juego y
componentes sin intercambiar (xor 0). El intercambio de a pares (8in64) que se usaba era incorrecto. Con esto Kratos aparece en la consola
(con parpadeo todavía). Ahora es el default en consola (textura, bytes del guest, xor 0); la autoprueba lo confirma en cada arranque.
Consola: ~16 fps, GPU ocupada ~50 ms por frame.
Parpadeo en consola (2026-11-30): 6 capturas seguidas: 5 con Kratos, 1 sin él y con el pilar del fondo donde va su cara (los contadores
de visibilidad leídos como 0: el juego lo da por oculto). Las teclas de sync/cachés/profundidad no lo cambian. Arreglo a probar: cada
contador se escribe en cuanto cuenta algo (vis_note), no sólo al cerrar la escena (en consola la escena tarda ~40 ms en enviarse).
Si sigue: RECOMP_LOG_VIS=1 en launch.txt registra cada escritura.
Conteo por escena en consola (2026-11-30): la escena 3D principal (0x9f3c8000) trae SIEMPRE 50905 vértices con esqueleto (sumando la
parte que cae antes y después del present: el aviso de pantalla llega en medio de la escena 3D del frame siguiente). El juego manda a
Kratos completo en todos los frames; el frame malo (1 de 24) sale del lado GPU / composición. Siguiente: capturar el target 3D directo
(L+R+arriba x4 = 0x9f3c8000; las capturas ahora guardan el target que se muestra).
CAUSA del parpadeo encontrada (2026-11-30): después de cada present no se volvía a enlazar la escena (bind_scene sólo en el camino de
captura). WHBGfx deja su contexto y el buffer de la TV; el present llega en medio de la escena 3D del frame siguiente, y los draws que
quedaban (los de Kratos) se dibujaban en el buffer de pantalla. Arreglo: bind_scene() tras cada present. Pendiente confirmar en consola.
Parpadeo CONFIRMADO arreglado en consola (2026-11-30). Siguiente: 30 fps fijos (después: generación de cuadros a 60, portando
runtime/gfx/framegen de PC a GX2). Agregado: tiempo de GPU por escena en el informe NATIV_PROF ("GPU by scene", sólo en consola) e
invalidación por lotes de las cachés de la GPU (una por tanda de comandos en vez de una por draw; L+R+ZL alterna, NATIV_GX2_INV_BATCH=0
la apaga). Consola antes: ~13 fps, GPU ~50 ms/frame.
GPU por escena en consola (2026-11-30): la escena 3D (0x9f3c8000) ~60 ms de GPU de ~74; el resto ~10 ms. Batching de invalidaciones:
sin cambio (se deja). Causa probable: shaders de píxeles con ~246 grupos ALU, casi todo conversión F16 emulada (la R700 no tiene
conversiones half nativas; CafeGLSL las arma con enteros). Nuevo RECOMP_GPU_F16=fast (usse_spirv.c): ~6 ops por conversión,
truncado como la Vita; pierde denormales/inf/NaN. En Cemu la imagen no cambia. Falta medir en consola.
RESULTADO F16 fast en consola (2026-11-30): GPU 74 -> 31.5 ms/frame, escena 3D 60 -> 25 ms, 11.7 -> 23.2 fps, sin cambios visibles.
Ahora es el default en Wii U. Cuello siguiente: hilo del juego = juego 15 ms + gráficos 27 ms (uniforms 9, packing 8, setup 5,
índices 2.4) -> ~43 ms. Para 30 fps: bajar la CPU de gráficos (otro núcleo) y algo más de GPU (registros F16 como floats, sRGB).
Hilo de gráficos (2026-11-30): el hilo del juego sólo copia draws/escenas/flips a una cola (gfx_gx2.c, fin del archivo); un hilo propio
("nativ gfx") los procesa en orden. Los avisos de la kick (fase de vértices y de fragmentos) se escriben recién cuando ese hilo leyó
los draws anteriores (gpu.c kick bajo __WIIU__ -> gfx_kick_defer -> W_WRITES); sceGpuSignalWait/Finish esperan a que se vacíe.
NATIV_GX2_WORKER=0 lo apaga, NATIV_GX2_AHEAD (1) flips que el juego puede ir adelantado. En Cemu 30 fps, imagen igual.
Consola con hilo de gráficos: 20 fps; el hilo principal se quedaba ~47 ms en el present (GX2DrawDone propio + el de
WHBGfxFinishRender) y la GPU ociosa esperando el flip. Cambio: present sin esperar a la GPU (GX2SwapScanBuffers + GX2Flush,
NATIV_PRESENT_SYNC=1 vuelve a WHB) y el arena se libera por cercos (GX2GetLastSubmittedTimeStamp / GX2GetRetiredTimeStamp).
Los tiempos de GPU (que necesitan esperar) ahora sólo con NATIV_PROF_GPU=1. En Cemu: present 0 ms, 30 fps.
Consola tras los cercos: 20.5 fps, present todavía ~45 ms: WHBGfxBeginRender espera que flipee cada swap anterior, y el flip
llega cuando la GPU termina ese frame. Reemplazado por una espera propia que deja hasta NATIV_PRESENT_INFLIGHT (2) swaps sin flipear.
Hilo de gráficos ~28-30 ms/frame: también al límite para 30 fps (próximo a recortar: uniforms ~10 ms, packing ~9 ms).
Consola con 2 frames en vuelo: 26.9 fps, present 12-17 ms; límite = hilo de gráficos ~33 ms (setup 7.5, uniforms 10.9 de los que
ventanas 4.3, packing 8.8, índices 2.6). Cambios: win_copy con memcpy para el layout de consola (antes caía al bucle genérico con
división por palabra) y dcbz sobre la memoria nueva del arena antes de escribirla (evita leer líneas de RAM, como PPSSPP Wii U).
Caché de programas secundarios probado: 1.7 aciertos de 142 por frame (cada draw sus matrices) -> apagado (NATIV_GX2_SECCACHE=1).
Consola tras memcpy+dcbz: hilo de gráficos 33 -> ~20 ms (uniforms 10.9 -> 2.0, packing 8.8 -> 4.3; índices 2.6 -> 5.6 por el dcbz),
~28 fps; límite = GPU (present espera ~31 ms). Shader de píxeles de Kratos con F16 fast: 89 grupos (antes 246), con 6 LOG + 6 EXP
del sRGB por software. Cambio: sRGB decodificado por la unidad de texturas (vista SRGB_R8_G8_B8_A8 de la textura RGBA8) y el
shader sin el fixup (usse_spirv_set_srgb_hw). NATIV_GX2_SRGB_HW=0 vuelve al de software. En Cemu la imagen no cambia.
**30 fps en consola** (2026-11-30) con sRGB por hardware: present 0.2 ms, hilo de gráficos ~20-22 ms (ocioso ~12), colores iguales.
Siguiente: punto 2, generación de cuadros a 60. La de PC (runtime/gfx/framegen) usa compute shaders (SDL_GPU); GX2/CafeGLSL no
tienen compute: hay que rehacer las pasadas como pixel shaders a render targets. Primero medir el margen de GPU (NATIV_PROF_GPU=1).
Video de introducción (Bink, IntroHUD.bk2, ~3.5 min) en consola a 15 fps: subir sus planos (U8 lineal 960x544 + chroma, formato
0x53c0) por la decodificación a RGBA8 costaba ~56 ms/frame. Ahora: textura UNORM_R8 con las filas copiadas tal cual y el swizzle
SWIZZLE1 como compMap (NATIV_GX2_NO_R8=1 lo apaga), con 3 imágenes en rotación (la GPU puede ir 2 frames atrás). En Cemu: subida
~0.1 ms, video a 30 fps, después entra al juego. NATIV_INPUT_AUTO=<seg>:<botones hex>,... simula pulsaciones (diagnóstico).
Cemu tiró "Unrecoverable error in Vulkan renderer" ~20 s dentro del juego (pendiente de ver si es de Cemu o nuestro).
Audio en consola (2026-11-30): el usuario no oía nada desde hacía varias pruebas; con NATIV_AUDIO_STATS=1 volvió. En Cemu el juego
manda sonido (rms 700-1900, playing 1). Sospecha: carrera de arranque del audio (intermitente). Agregado: aviso en el log al empezar
a sonar cada puerto, si la voz deja de avanzar >500 ms ("voice stuck") y cada reinicio del ring (underrun/pile-up).
Pantalla negra en el video de intro: el log muestra que el video sigue subiendo frames hasta el final (~124 s, igual que en Cemu,
donde se ve imagen a los 95 s y después entra al juego). Pendiente: capturas durante el negro.
Gameplay alcanzado en consola (2026-11-30, primer nivel, HUD y peleas bien). Lento al entrar: 15 shaders nuevos, ~1 s cada vertex
shader en CafeGLSL (sólo la primera vez: después de la caché de la SD). Congelamiento al apretar + (pausa): el log se cortaba porque
el guardado y el watchdog viven en el bucle del hilo principal. Nuevo: hilo vigilante propio (stubs.c watch_thread): guarda el log cada
2 s y, si el hilo principal o las llamadas del juego se detienen 4 s, escribe "STALL" con dónde está cada hilo (gx2_debug_state,
marcadores gx2_main_at/gx2_worker_at) y la última llamada de cada hilo del juego.
Cemu: "Failed to allocate descriptor sets" al entrar al gameplay (Cemu crea descriptores por cada textura de ventana en una dirección
del arena distinta): limitación de Cemu; en consola no aplica. Arreglo posible: un anillo fijo de texturas de ventana.
Gameplay en consola (2026-11-30): 600-950 draws/frame, 5-10 fps. Hilo de gráficos 95-163 ms (packing 34-60, "índices" 28-48 por
recorrer los 1024+1024 slots de los cachés en cada draw, setup 12-21), hilo principal 24-37 ms de comandos. Cambios:
- cachés de vértices/índices con tabla hash + pila de libres (KMap), 4096 entradas, mínimos VC_MIN 32 / IC_MIN 24; un draw reempaquetado
  dos frames seguidos se marca "dyn" y vuelve al arena (partículas, UI).
- filtro de estado en exec_draw: shaders, viewport/scissor, depth/stencil/blend/máscaras/cull sólo si cambian (NATIV_GX2_STATECACHE=0
  lo apaga); un render target muestreado invalida su caché de texturas una vez tras dibujarse (Target.drawn), no en cada draw.
- watchdog: también salta si el juego deja de presentar frames 4 s.
- Panel trasero: ZL + stick izquierdo mueve un puntero (amarillo; rojo al tocar con B o ZR), dibujado sobre la imagen.
- L/R del GamePad como L1/R1: RECOMP_CTRL2_L1R1=1 en launch.txt (como el RUN_ENV de PC).
Menú en Cemu: packing 2.0 -> 0.4 ms (vertex cache 91 aciertos/frame).
CAUSA de "sin sonido" + "pantalla negra tras el video" (2026-11-30, el watchdog lo mostró): el hilo de audio del juego (puerto 1) y
el de Bink (puerto 2) quedaban para siempre en sceAudioOutOutput -> audio_output esperando que la voz AX avance; en consola a veces
no avanza. Bink sincroniza el video con el audio: el video se detenía (negro). Arreglo: la espera vigila la voz; 250 ms quieta ->
AXSetVoiceState PLAYING otra vez (log "told to play again"); 1 s -> se abandona la espera y el puerto rearranca (log "started over").
Pendiente: por qué la voz no avanza (el log dirá running 0/1).
Log siguiente: la voz AX "running 1/1" pero currentOffset siempre 0 (el DSP nunca la procesa). AX se inicializaba desde el hilo de
audio del juego (núcleo 2) en medio del arranque -> ahora audio_wiiu_init() en el hilo principal (núcleo 1) al iniciar (stubs.c).
Congelamiento en gameplay sin STALL (la consola entera): sospecha de cuelgue de GPU; probar NATIV_GX2_STATECACHE=0.
Gameplay: vertex cache 313 aciertos/frame, packing 6.6k vértices (antes 45-90k), 11.9 fps.
Sonido OK en consola con AX iniciado en el hilo principal (2026-11-30). Congelamiento en gameplay sigue (también con
NATIV_GX2_STATECACHE=0), siempre unos segundos después de abrir 3B06DG.at9, sin STALL. Agregado al informe: memoria del heap por
defecto (sondeo con MEMAllocFromDefaultHeapEx 64 MB -> 256 KB; MEMGetTotalFreeSizeForExpHeap del heap base da 0). Log al SD cada 1 s.
Log con memoria: el heap por defecto sigue dando >=32 MB hasta el final; cachés 7 MB -> no es memoria. Antes del corte, underruns del
audio (todo se frena) y nada más. Nuevo: manejador de excepciones de CPU (stubs.c, OSSetExceptionCallbackEx DSI/ISI/program en
todos los núcleos): escribe PC/LR/DAR/registros/pila al log y los muestra en pantalla con OSFatal (foto -> addr2line con build/gow.elf).
CAUSA del congelamiento en gameplay (2026-11-30, el manejador de excepciones lo mostró en pantalla): DSI en el hilo "nativ gfx",
usse_get escribiendo en 0 tras un calloc que devolvió NULL (addr2line con build/gow.elf; PC 0x0c0890d4 = 0x020890d4 del elf). El heap
del host (malloc y el heap por defecto comparten la memoria que deja la ventana del guest, ~192 MB) se llenaba con las texturas: las
UBC1/2/3 (0x85-0x87) se descomprimían a RGBA8 (4-8x). Arreglo: BC1/2/3 nativos en GX2 (gfx_texture_blocks, pitch de GX2 en bloques:
BC1 256x256 -> pitch 64, 32768 bytes), vista SRGB_BCn para gamma; NATIV_GX2_NO_BC=1 vuelve a descomprimir. usse_get devuelve 0 sin
memoria en vez de caerse. En Cemu el menú se ve igual.
BC lineal colgó la GPU de la consola al arrancar (watchdog: main thread en "present: to the screens", GPU retired 629 < submitted 644
sin avanzar; la primera textura del juego es UBC1 960x544). Ahora: textura BC tiled (GX2_TILE_MODE_DEFAULT) + superficie lineal de
staging; el hilo de gráficos escribe los bloques en el staging y encola C_TEXCOPY, el hilo principal hace GX2CopySurface (la GPU
tilea). Pendiente: liberar el staging tras la copia (hoy ocupa memoria igual que la BC, aún 2-4x menos que RGBA8).
BC tiled por copia: arranca, juega y "+" funciona en consola, pero texturas BC con bloques negros/desordenados (Cemu bien).
Cambios: BC en TILED_1D_THIN1 (sin bank/pipe swizzle del 2D; NATIV_GX2_BC_TILE=<modo> para probar otro), NATIV_GX2_BC_SYNC=1
(GX2DrawDone tras la copia, diagnóstico); staging por subida y retirado a los VC_AGE frames (no duplica memoria); tope de cachés
de vértices/índices 48 -> 24 MB (con 48 el heap quedó con un bloque de 512 KB). Gameplay ~16-22 fps; setup+secondary 15-17 ms.
Con 1D + GX2CopySurface (y también con NATIV_GX2_BC_SYNC=1) las BC seguían con bloques faltantes en consola: la copia de la GPU no
sirve para BC. Ahora el tiling 1D lo hace la CPU (micro tiles de 8x8 bloques, orden de AddrLib: 64 bits x0 y0 x1 x2 y1 y2, 128 bits
y0 x0 x1 x2 y1 y2), sin copia ni staging. En Cemu (que reproduce el tiling real) el menú se ve bien. NATIV_GX2_BC_GPUCOPY=1 vuelve
a la copia por GPU.
BC con tiling 1D por CPU: FUNCIONA en consola (texturas bien, pasa la puerta, 30 fps en zonas tranquilas, 17-22 en peleas).
Pantalla blanca tras "+" (el juego sigue, sólo imagen blanca): el log muestra 236 draws / ~890 triángulos por frame, casi sin
ventanas de huesos (no se dibuja el 3D) y nada sin soporte. Agregado: L+R+minus también escribe el trace del frame siguiente;
nota en el log si una textura no entra en memoria (se dibuja blanca).
