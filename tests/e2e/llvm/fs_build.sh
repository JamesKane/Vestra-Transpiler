#!/bin/sh
# The LLVM backend's freestanding check (§15.5): build SRC with
# `--backend=llvm --no-libc` and compile the .ll to an object for TRIPLE, so
# the IR (its inline asm included) is valid there; then build the same SRC
# with the C++ backend's freestanding profile and require that the LLVM
# object leaves no symbol undefined that the C++ one doesn't (a stray
# malloc, printf, memcpy or __atomic_* call would).
#
# MODE is -c (assemble) or -fsyntax-only, for a triple this compiler has no
# backend for (Apple clang and RISC-V); EXTRA is passed to both compiles.
#
# usage: fs_build.sh VESTRA CXX SRC WORKDIR TRIPLE MODE [EXTRA] [VESTRA_FLAGS]
set -u
vestra=$1 cxx=$2 src=$3 dir=$4 triple=$5 mode=$6 extra=${7:-} vflags=${8:-}
stem=$(basename "$src" .vst)
rm -rf "$dir" && mkdir -p "$dir/ll" "$dir/cpp" || exit 1
"$vestra" build --backend=llvm --no-libc $vflags "$src" -o "$dir/ll" >/dev/null || exit 1
if [ "$mode" != "-c" ]; then
    # No backend to assemble with: check the IR parses and verifies.
    "$cxx" --target="$triple" $extra -Wno-override-module -O2 -S -emit-llvm -x ir \
        "$dir/ll/$stem.ll" -o /dev/null 2>"$dir/ll.err"
    rc=$?
    if [ $rc -ne 0 ] && ! grep -q "No available targets\|unable to create target" "$dir/ll.err"; then
        cat "$dir/ll.err"
        exit 1
    fi
    exit 0
fi
# -O0 keeps every function, unused internal ones too, so all of their inline
# asm is assembled; -O2 is the object compared with the C++ one.
"$cxx" --target="$triple" $extra -Wno-override-module -O0 -c -x ir "$dir/ll/$stem.ll" \
    -o "$dir/ll/$stem.O0.o" || exit 1
"$cxx" --target="$triple" $extra -Wno-override-module -O2 -c -x ir "$dir/ll/$stem.ll" \
    -o "$dir/ll/$stem.o" || exit 1
"$vestra" build --no-libc $vflags "$src" -o "$dir/cpp" >/dev/null || exit 1
"$cxx" --target="$triple" $extra -ffreestanding -nostdlibinc -fno-exceptions -fno-rtti \
    -std=c++26 -O2 -c -I"$dir/cpp" "$dir/cpp/$stem.cpp" -o "$dir/cpp/$stem.o" || exit 1
nm -u "$dir/ll/$stem.o" | awk '{print $NF}' | sort -u >"$dir/ll.undef"
nm -u "$dir/cpp/$stem.o" | awk '{print $NF}' | sort -u >"$dir/cpp.undef"
extra_syms=$(comm -23 "$dir/ll.undef" "$dir/cpp.undef")
if [ -n "$extra_syms" ]; then
    echo "fs_build: the LLVM object needs symbols the C++ freestanding object doesn't:"
    echo "$extra_syms"
    exit 1
fi
exit 0
