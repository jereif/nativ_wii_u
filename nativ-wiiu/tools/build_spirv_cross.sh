#!/bin/sh
# tools/build_spirv_cross.sh: SPIRV-Cross (third_party/spirv-cross, Apache 2.0) for the Wii U -- its core, GLSL back end and
# C API, as build/spirv-cross-ppc/libspirv-cross.a, for the GX2 backend (nativ runtime/platform/wiiu/gfx_gx2.c)
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
SC="$HERE/third_party/spirv-cross/SPIRV-Cross-vulkan-sdk-1.4.363.0"; OUT="$HERE/build/spirv-cross-ppc"
CXX=${DKP_POSIX:-/c/devkitPro/opt/devkitpro}/devkitPPC/bin/powerpc-eabi-g++; AR=${DKP_POSIX:-/c/devkitPro/opt/devkitpro}/devkitPPC/bin/powerpc-eabi-ar
mkdir -p "$OUT"
for f in spirv_cross spirv_parser spirv_cross_parsed_ir spirv_cfg spirv_glsl spirv_cross_c spirv_cross_util; do
	"$CXX" ${SPVC_OPT:--O0} -mcpu=750 -meabi -mhard-float -std=c++17 -DSPIRV_CROSS_C_API_GLSL=1 -ffunction-sections -fdata-sections -I"$SC" -c "$SC/$f.cpp" -o "$OUT/$f.o" &
done
wait
rm -f "$OUT/libspirv-cross.a"; "$AR" rcs "$OUT/libspirv-cross.a" "$OUT"/*.o
echo "built $OUT/libspirv-cross.a"
