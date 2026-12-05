#!/bin/sh
# build_rpx.sh <out.rpx> <source.c|object.o>... [-- extra compiler/linker flags]: a WUT RPX with devkitPPC, without make.
# DEVKITPRO defaults to the Windows install's MSYS2-style path; gcc needs the Windows spelling for the specs' getenv.
set -e
DKP_POSIX=${DKP_POSIX:-/c/devkitPro/opt/devkitpro}
export DEVKITPRO=${DEVKITPRO:-C:/devkitPro/opt/devkitpro}
CC="$DKP_POSIX/devkitPPC/bin/powerpc-eabi-gcc"
ELF2RPL="$DKP_POSIX/tools/bin/elf2rpl"
out=$1; shift
srcs=""; extra=""
while [ $# -gt 0 ]; do
	if [ "$1" = "--" ]; then shift; extra="$*"; break; fi
	srcs="$srcs $1"; shift
done
ARCH="-mcpu=750 -meabi -mhard-float"
CFLAGS="$ARCH -O2 -ffunction-sections -fdata-sections -D__WIIU__ -D__WUT__ -I$DKP_POSIX/wut/include -I$DKP_POSIX/wut/usr/include"
objs=""
for s in $srcs; do
	case $s in
	*.c) o="${out%.rpx}_$(basename "${s%.c}").o"; "$CC" $CFLAGS $extra -c "$s" -o "$o"; objs="$objs $o" ;;
	*) objs="$objs $s" ;;
	esac
done
"$CC" $ARCH -specs="$DEVKITPRO/wut/share/wut.specs" $objs $extra -L"$DKP_POSIX/wut/lib" -lwut -o "${out%.rpx}.elf"
"$ELF2RPL" "${out%.rpx}.elf" "$out"
echo "built $out"
