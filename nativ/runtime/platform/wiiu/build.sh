#!/bin/sh
# runtime/platform/wiiu/build.sh <recomp dir> <out.rpx>: a game's recompiled C (game*.c, mod_*.c) and the part of the
# runtime that runs on the Wii U so far (the core: kernel, memory, files, the C library; graphics, audio, input and
# networking are stubs.c's), compiled with devkitPPC and linked by wut into an RPX. Objects are kept per directory
# (<recomp dir>/obj_wiiu) and rebuilt when their source is newer. NATIV_WIIU_JOBS: parallel compiles (default 8).
set -e
RT=$(cd "$(dirname "$0")/../.." && pwd); ROOT=$(cd "$RT/.." && pwd)
RECOMP=$(cd "$1" && pwd); OUT=$2
DKP_POSIX=${DKP_POSIX:-/c/devkitPro/opt/devkitpro}
export DEVKITPRO=${DEVKITPRO:-C:/devkitPro/opt/devkitpro}
CC="$DKP_POSIX/devkitPPC/bin/powerpc-eabi-gcc"; CXX="$DKP_POSIX/devkitPPC/bin/powerpc-eabi-g++"
# the GX2 backend's shader chain: SPIRV-Cross (its PowerPC build: nativ-wiiu/tools/build_spirv_cross.sh) and CafeGLSL
NWU=${NATIV_WIIU_DIR:-$(cd "$ROOT/../nativ-wiiu" && pwd)}
SPVC="$NWU/third_party/spirv-cross/SPIRV-Cross-vulkan-sdk-1.4.363.0"; SPVC_LIB="$NWU/build/spirv-cross-ppc/libspirv-cross.a"
CAFE="$NWU/third_party/cafeglsl/wiiu-ppc/cafeglsl-1.0.0-rc1-wiiu-ppc"
ELF2RPL="$DKP_POSIX/tools/bin/elf2rpl"
# NATIV_LTO=1 (2026-12-01): the game's parts compiled to GIMPLE and optimised together at the link (-flto): a call across parts, or to a
# function of the same part GCC left as a call, can be inlined, and the registers a call wrote to the Cpu and its callee read back
# need not go through memory. Its own object folder, so the usual build stays as it was
GOPT=${NATIV_GAME_OPT:--O2}
LTOF=""; LTOL=""; OBJN=obj_wiiu
if [ "$GOPT" != "-O2" ]; then OBJN=${OBJN}_$(echo "$GOPT" | tr -cd 'a-zA-Z0-9'); fi
if [ "${NATIV_LTO:-0}" = 1 ]; then LTOF="-flto=${NATIV_LTO_JOBS:-16} -fno-fat-lto-objects"; LTOL="-flto=${NATIV_LTO_JOBS:-16} $GOPT -ffp-contract=off -flto-partition=balanced"; OBJN=${OBJN}_lto; fi
# NATIV_BOUNDS=1 (2026-12-03): every guest access checked against the window (rt.h RECOMP_WIIU_BOUNDS), its own objects
if [ "${NATIV_BOUNDS:-0}" = 1 ]; then OBJN=${OBJN}_bounds; fi
# NATIV_NO_SCALAR_FZ=1: direct VFP float ops without per-op noinline FZS calls (rt.h RECOMP_NO_SCALAR_FZ)
NOFZF=""; if [ "${NATIV_NO_SCALAR_FZ:-0}" = 1 ]; then OBJN=${OBJN}_nofz; NOFZF="-DRECOMP_NO_SCALAR_FZ"; fi
FASTFZF=""; if [ "${NATIV_FAST_FZF:-0}" = 1 ]; then OBJN=${OBJN}_fastfzf; FASTFZF="-DRECOMP_FAST_FZF"; fi
PSF=""; if [ "${NATIV_WIIU_PS:-0}" = 1 ]; then OBJN=${OBJN}_ps; PSF="-DRECOMP_WIIU_PS"; fi
# NATIV_FPROF=1: function-level sampling profiler on the main thread (rt.h RECOMP_FPROF, stubs.c fprof_start)
FPROFF=""; if [ "${NATIV_FPROF:-0}" = 1 ]; then OBJN=${OBJN}_fprof; FPROFF="-DRECOMP_FPROF"; fi
# NATIV_HOT_O3="game_part5 ...": compile only the listed hot parts with -O3 (keeps .text under the ~32 MB RPX limit)
if [ -n "${NATIV_HOT_O3:-}" ]; then OBJN=${OBJN}_hoto3; fi
OBJ="$RECOMP/$OBJN"; mkdir -p "$OBJ/rt" "$OBJ/game" "$OBJ/zlib"
ARCH="-mcpu=750 -meabi -mhard-float"
if [ "${NATIV_WIIU_PS:-0}" = 1 ]; then ARCH="$ARCH -Wa,-mgekko"; fi
# (2026-12-04) the Espresso's stwcx. erratum: espresso_as.py puts a dcbst before every stwcx. the compiler emits (NATIV_ESPRESSO_FIX=0: not).
# NATIV_PYTHON (convert.py sets it): the Python that runs it -- MSYS2's own python reads D:/ paths as relative ones
if [ "${NATIV_ESPRESSO_FIX:-1}" = 1 ]; then ARCH="$ARCH -wrapper ${NATIV_PYTHON:-python},$(cygpath -m "$RT/platform/wiiu/espresso_as.py" 2>/dev/null || echo "$RT/platform/wiiu/espresso_as.py")"; fi
BOUNDSF=""; if [ "${NATIV_BOUNDS:-0}" = 1 ]; then BOUNDSF="-DRECOMP_WIIU_BOUNDS"; fi
COMMON="$ARCH -O2 -ffp-contract=off -fno-strict-aliasing -ffunction-sections -fdata-sections -D__WIIU__ -D__WUT__ $BOUNDSF $NOFZF $FASTFZF $PSF $FPROFF -I$DKP_POSIX/wut/include"   # (-DRECOMP_FPROF: the game-code profiler, rt.h ENTER: on for a profile, off for play)
INC=""; for d in core gfx audio media input net ui platform debug; do INC="$INC -I$RT/$d"; done
RTFLAGS="$COMMON -w -I$SPVC -I$CAFE/include -include $RT/platform/wiiu/wiiu_compat.h $INC -I$ROOT/recompiler -I$ROOT -I$ROOT/toolchain/zlib-src -D_POSIX_THREAD_SAFE_FUNCTIONS"
GAMEFLAGS="$COMMON $GOPT -w -I$ROOT/recompiler -I$RECOMP $LTOF"
JOBS=${NATIV_WIIU_JOBS:-8}
# NATIV_WIIU_TITLE=<title> (2026-12-05, wiiu_game.py sets it from the pack): the RPX knows its game and reads nativ/<title>/launch.txt and
# nativ/<title>/override.txt (platform_wiiu.c); without it, the card's nativ/launch.txt as before. Kept in a header in the objects'
# folder (one per generated-code folder: one game), platform_wiiu.o rebuilt when it changes
TITLEH="$OBJ/rt/wiiu_title.h"; TITLEW="#define NATIV_WIIU_TITLE \"${NATIV_WIIU_TITLE:-}\""
if [ -z "${NATIV_WIIU_TITLE:-}" ]; then TITLEW="/* no title: the card's nativ/launch.txt */"; fi
# NATIV_CONSOLE_LOCK=<64 hex digits> (2026-12-11, convert.py sets it): the player's otp.bin fingerprint -- the game starts only on
# that console (console_lock_wiiu.c, through Aroma's Mocha: libmocha in nativ-wiiu/third_party). Unset: no lock (every other build)
if [ -n "${NATIV_CONSOLE_LOCK:-}" ]; then
	case "$NATIV_CONSOLE_LOCK" in *[!0-9a-f]*) echo "NATIV_CONSOLE_LOCK: 64 lowercase hex digits"; exit 1 ;; esac
	[ ${#NATIV_CONSOLE_LOCK} = 64 ] || { echo "NATIV_CONSOLE_LOCK: 64 lowercase hex digits"; exit 1; }
	TITLEW="$TITLEW
#define NATIV_CONSOLE_LOCK \"$NATIV_CONSOLE_LOCK\""
fi
MOCHA="$NWU/third_party/libmocha"
if [ ! -f "$TITLEH" ] || [ "$(cat "$TITLEH")" != "$TITLEW" ]; then printf '%s\n' "$TITLEW" > "$TITLEH"; rm -f "$OBJ/rt/platform_wiiu.o"; fi
RTFLAGS="$RTFLAGS -I$OBJ/rt"
# the sound (NGS mixer, ATRAC9 decoder): -O3 and fused multiply-adds (fmadd) -- its float math needn't match the Vita bit for bit
FASTF="-O3 -ffp-contract=fast"

compile() {   # flags src obj
	if [ ! -f "$3" ] || [ "$2" -nt "$3" ] || [ "$ROOT/recompiler/rt.h" -nt "$3" ]; then echo "$CC $1 -c $2 -o $3"; fi
}
{
	for s in main hle libc io sysmem kernel settings fios psarc trophy apputil metrics; do compile "$RTFLAGS" "$RT/core/$s.c" "$OBJ/rt/$s.o"; done
	compile "$RTFLAGS" "$RT/platform/wiiu/platform_wiiu.c" "$OBJ/rt/platform_wiiu.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/stubs.c" "$OBJ/rt/stubs.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/sync_wiiu.c" "$OBJ/rt/sync_wiiu.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/udplog_wiiu.c" "$OBJ/rt/udplog_wiiu.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/fsio_wiiu.c" "$OBJ/rt/fsio_wiiu.o"
	compile "$RTFLAGS -I$MOCHA/include" "$RT/platform/wiiu/console_lock_wiiu.c" "$OBJ/rt/console_lock_wiiu.o"
	if [ ! -f "$OBJ/rt/mocha_utils.o" ] || [ "$MOCHA/source/utils.cpp" -nt "$OBJ/rt/mocha_utils.o" ]; then echo "$CXX $COMMON -w -I$MOCHA/include -c $MOCHA/source/utils.cpp -o $OBJ/rt/mocha_utils.o"; fi   # (libmocha's OTP read: only linked in when the lock calls it)
	compile "$RTFLAGS" "$RT/platform/wiiu/fsa_direct_wiiu.c" "$OBJ/rt/fsa_direct_wiiu.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/audio_wiiu.c" "$OBJ/rt/audio_wiiu.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/input_wiiu.c" "$OBJ/rt/input_wiiu.o"
	compile "$RTFLAGS" "$RT/input/motion.c" "$OBJ/rt/motion.o"
	compile "$RTFLAGS" "$RT/gfx/display.c" "$OBJ/rt/display.o"
	compile "$RTFLAGS" "$RT/gfx/gpu.c" "$OBJ/rt/gpu.o"
	compile "$RTFLAGS" "$RT/gfx/gxm_sony.c" "$OBJ/rt/gxm_sony.o"
	compile "$RTFLAGS" "$RT/media/video.c" "$OBJ/rt/video.o"
	compile "$RTFLAGS" "$RT/media/jpeg.c" "$OBJ/rt/jpeg.o"
	compile "$RTFLAGS" "$RT/audio/audiodec.c" "$OBJ/rt/audiodec.o"
	compile "$RTFLAGS" "$RT/platform/wiiu/gfx_gpu_stub.c" "$OBJ/rt/gfx_gpu_stub.o"
	compile "$RTFLAGS -O3" "$RT/platform/wiiu/gfx_gx2.c" "$OBJ/rt/gfx_gx2.o"   # (-O3: the graphics worker, the busiest thread)
	# (2026-12-05) NATIV_SHADER_RPL=1: SPIRV-Cross and CafeGLSL in nativ_shaders.rpl (the RPX's code must stay under 32 MiB)
	if [ "${NATIV_SHADER_RPL:-0}" = 1 ]; then
		mkdir -p "$OBJ/rpl"; rm -f "$OBJ/rt/shaders_glsl.o"
		compile "$RTFLAGS" "$RT/platform/wiiu/shaders_stub.c" "$OBJ/rt/shaders_stub.o"
		compile "$RTFLAGS" "$RT/platform/wiiu/shaders_glsl.c" "$OBJ/rpl/shaders_glsl.o"
		compile "$RTFLAGS" "$RT/platform/wiiu/shaders_rpl.c" "$OBJ/rpl/shaders_rpl.o"
	else
		rm -f "$OBJ/rt/shaders_stub.o"
		compile "$RTFLAGS" "$RT/platform/wiiu/shaders_glsl.c" "$OBJ/rt/shaders_glsl.o"
	fi
	GFDO="$OBJ/rt/gfx_gx2_gfd.o"; if [ "${NATIV_SHADER_RPL:-0}" = 1 ]; then rm -f "$GFDO"; GFDO="$OBJ/rpl/gfx_gx2_gfd.o"; mkdir -p "$OBJ/rpl"; fi   # (its GFD writer is CafeGLSL's: with it)
	if [ ! -f "$GFDO" ] || [ "$RT/platform/wiiu/gfx_gx2_gfd.cpp" -nt "$GFDO" ]; then echo "$CXX $COMMON -std=c++17 -I$CAFE/include -c $RT/platform/wiiu/gfx_gx2_gfd.cpp -o $GFDO"; fi   # (the shader cache's GFD writer: C++)
	for s in gfx_dispatch gfx_soft usse usse_spirv; do compile "$RTFLAGS -O3" "$RT/gfx/$s.c" "$OBJ/rt/$s.o"; done   # (-O3: the secondary programs' interpreter and the vertex packer run on the graphics worker)   # (the software renderer, RECOMP_GFX=soft; its decoders and packer serve the GX2 backend too)
	compile "$RTFLAGS" "$RT/platform/wiiu/present_wiiu.c" "$OBJ/rt/present_wiiu.o"
	if [ ! -f "$OBJ/rt/ppc_trampoline.o" ] || [ "$RT/platform/wiiu/ppc_trampoline.S" -nt "$OBJ/rt/ppc_trampoline.o" ]; then echo "$CC $ARCH -c $RT/platform/wiiu/ppc_trampoline.S -o $OBJ/rt/ppc_trampoline.o"; fi
	compile "$RTFLAGS $FASTF" "$RT/audio/ngs.c" "$OBJ/rt/ngs.o"
	mkdir -p "$OBJ/at9"; for s in "$ROOT"/third_party/libatrac9/*.c; do compile "$COMMON -w $FASTF" "$s" "$OBJ/at9/$(basename "${s%.c}").o"; done
	mkdir -p "$OBJ/faad2"; for s in "$ROOT"/third_party/libfaad2/*.c; do compile "$COMMON -w $FASTF -I$ROOT/third_party/libfaad2" "$s" "$OBJ/faad2/$(basename "${s%.c}").o"; done
	for s in adler32 crc32 inffast inflate inftrees zutil uncompr; do compile "$COMMON -w" "$ROOT/toolchain/zlib-src/$s.c" "$OBJ/zlib/$s.o"; done
	# the game's own host code (packs/<title>/*.c: the hooks its pack's HOOKS / IHOOKS place)
	rm -rf "$OBJ/pack"
	if [ -n "${NATIV_WIIU_TITLE:-}" ]; then
		for s in "$ROOT/packs/$NATIV_WIIU_TITLE"/*.c; do
			[ -f "$s" ] || continue
			mkdir -p "$OBJ/pack"; compile "$RTFLAGS" "$s" "$OBJ/pack/$(basename "${s%.c}").o"
		done
	fi
	for s in "$RECOMP"/game*.c "$RECOMP"/mod_*.c; do
		bn=$(basename "${s%.c}"); gf="$GAMEFLAGS"
		case " ${NATIV_HOT_O3:-} " in *" $bn "*) gf="$GAMEFLAGS -O3" ;; esac
		compile "$gf" "$s" "$OBJ/game/$bn.o"
	done
	for s in "$RECOMP"/game*_ppc*.S "$RECOMP"/mod_*_ppc*.S; do
		[ -f "$s" ] || continue
		bn=$(basename "${s%.S}")
		if [ ! -f "$OBJ/game/$bn.o" ] || [ "$s" -nt "$OBJ/game/$bn.o" ]; then echo "$CC $ARCH $FPROFF -c $s -o $OBJ/game/$bn.o"; fi
	done
} > "$OBJ/jobs.txt"
n=$(wc -l < "$OBJ/jobs.txt"); echo "wiiu: $n files to compile"
if [ "$n" -gt 0 ]; then
	# (each line one compile; a failure stops the build after the running ones finish)
	tr '\n' '\0' < "$OBJ/jobs.txt" | xargs -0 -P "$JOBS" -I{} sh -c '{} || { echo "FAILED: {}" >&2; exit 255; }'
fi
# newlib's locks and condition variables on OSMutex/OSCondition (sync_wiiu.c: Cemu's OSFastCond_Wait loses a wake-up)
WRAP=""; for f in lock_acquire lock_try_acquire lock_release lock_close lock_acquire_recursive lock_try_acquire_recursive lock_release_recursive lock_close_recursive cond_signal cond_broadcast cond_close cond_wait cond_wait_recursive; do WRAP="$WRAP -Wl,--wrap=__syscall_$f"; done
# the system's file calls, all made by one thread of ours off core 2 (fsio_wiiu.c)
for f in ChangeDir ChangeMode CloseDir CloseFile FlushFile GetDeviceInfo GetFreeSpaceSize GetStat GetStatFile MakeDir OpenDir OpenFileEx ReadDir ReadFile Remove Rename RewindDir SetPosFile TruncateFile WriteFile; do WRAP="$WRAP -Wl,--wrap=FSA$f"; done
# no drawing once the screen is handed to HOME (stubs.c)
WRAP="$WRAP -Wl,--wrap=ProcUIDrawDoneRelease"
SHADERLIBS="$SPVC_LIB $CAFE/lib/libcafeglsl.a"
PACKOBJS=""; if [ -d "$OBJ/pack" ]; then PACKOBJS=$(echo "$OBJ"/pack/*.o); fi
if [ "${NATIV_SHADER_RPL:-0}" = 1 ]; then
	SHADERLIBS=""
	# nativ_shaders.rpl, beside the RPX (shaders_rpl.c): wut's RPL entry, its exports from shaders_exports.def
	"$DEVKITPRO/tools/bin/rplexportgen" "$RT/platform/wiiu/shaders_exports.def" "$OBJ/rpl/exports.s"
	"$CC" $ARCH -x assembler-with-cpp -c "$OBJ/rpl/exports.s" -o "$OBJ/rpl/exports.o"
	RPL="$(dirname "$OUT")/nativ_shaders.rpl"
	"$CXX" $ARCH -specs="$DEVKITPRO/wut/share/wut.specs" -specs="$DEVKITPRO/wut/share/rpl.specs" "$OBJ"/rpl/*.o "$SPVC_LIB" "$CAFE/lib/libcafeglsl.a" -L"$DKP_POSIX/wut/lib" -lwut -lstdc++ -lm -Wl,--gc-sections -Wl,-u,InitGLSLCompiler -Wl,--entry=nativ_rpl_start -o "${RPL%.rpl}.elf"
	"$ELF2RPL" --rpl "${RPL%.rpl}.elf" "$RPL"
	echo "built $RPL"
fi
# NATIV_BIG_TEXT=1 (2026-12-08): code over 32 MiB. ld adds a long-branch stub after an input section when a call can't reach,
# and the start-up's __init is made of such sections: the stub for __do_global_ctors_aux landed in the middle of it, and the
# constructors ran again and again ("Abort called" before main). wut's linker script, with .init, .fini and the C runtime's
# own code first in .text, so no stub is needed there
WUTSPECS="$DEVKITPRO/wut/share/wut.specs"
if [ "${NATIV_BIG_TEXT:-0}" = 1 ]; then
	awk '/KEEP \(\*\(SORT_NONE\(\.fini\)\)\)/ { next } { print } /KEEP \(\*\(SORT_NONE\(\.init\)\)\)/ { print "      KEEP (*(SORT_NONE(.fini)))"; print "      *crtbegin.o(.text .text.*) *crtbegin?.o(.text .text.*)"; print "      *crtend.o(.text .text.*) *crtend?.o(.text .text.*)" }' "$DEVKITPRO/wut/share/wut.ld" > "$OBJ/wut_big.ld"
	sed "s#%:getenv(DEVKITPRO /wut/share/wut.ld)#$(cygpath -m "$OBJ/wut_big.ld")#" "$DEVKITPRO/wut/share/wut.specs" > "$OBJ/wut_big.specs"
	grep -q 'crtend' "$OBJ/wut_big.ld" && grep -q 'wut_big.ld' "$OBJ/wut_big.specs" || { echo "NATIV_BIG_TEXT: wut's linker files aren't as expected"; exit 1; }
	WUTSPECS="$OBJ/wut_big.specs"
fi
# (the link-time optimiser's parts in parallel need a make: without one they ran one at a time, ~30 min for a big game)
if [ -z "${MAKE:-}" ] && [ -x "$ROOT/toolchain/llvm-mingw/bin/mingw32-make.exe" ]; then export MAKE="$(cygpath -m "$ROOT/toolchain/llvm-mingw/bin/mingw32-make.exe")"; fi
"$CXX" $ARCH $LTOL $WRAP -specs="$WUTSPECS" "$OBJ"/rt/*.o "$OBJ"/zlib/*.o "$OBJ"/at9/*.o "$OBJ"/faad2/*.o "$OBJ"/game/*.o $PACKOBJS $SHADERLIBS -L"$DKP_POSIX/wut/lib" -lwut -lstdc++ -lm -o "${OUT%.rpx}.elf"
"$ELF2RPL" "${OUT%.rpx}.elf" "$OUT"
echo "built $OUT"
